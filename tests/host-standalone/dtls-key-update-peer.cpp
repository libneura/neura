// A DTLS 1.3 client over the pinned OpenSSL library that requests a key update, for the key-update cases of
// tests/stdlib/net-tls/dtls-loopback.py. OpenSSL's s_client takes the update as a typed command, which cannot be
// given through a pipe on Windows (it reads a piped standard input before it looks at the socket), so this peer
// does what those cases typed, on every platform.
//
//   neura_dtls_key_update_peer 127.0.0.1:PORT CA CERTIFICATE KEY SERVER-NAME
//
// It connects to PORT (the test's relay), completes a mutually authenticated handshake that verifies SERVER-NAME,
// and then follows the lines on its standard input, each read only between protocol steps:
//
//   READY                printed after the handshake; then it waits for a line
//   RECEIVED pong-one    after it sent ping-one and read the answer; then it waits for a line
//   KEYUPDATE            after it requested a key update (SSL_KEY_UPDATE_REQUESTED) and sent it
//   UPDATED              once its update was acknowledged
//   RECEIVED pong-two    after ping-two and its answer under the new keys; the server sends its reciprocal update
//                        with its next record, so it must have arrived and been acknowledged by then
//   RESULT ok            after close_notify
//
// Every handshake, ACK and alert record is printed as "MSG >>> NAME" (sent) or "MSG <<< NAME" (received), as
// s_client -msg names them. Every wait is bounded; a failure prints "ERROR " and a reason and exits 1.

// Winsock before anything that may include windows.h.
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
// The headers and order of src/platform/windows.hpp, through which src/nvm/socket_provider.cpp gets
// SIO_UDP_CONNRESET: <mswsock.h> declares it, after the Winsock definitions and before <windows.h>.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <sys/select.h>
#endif

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/ssl.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string>

namespace {

using Clock = std::chrono::steady_clock;
constexpr auto step_limit = std::chrono::seconds(15);
// The fixture's messages: a name padded to 256 characters and a newline (wire_text in dtls-loopback.py).
constexpr std::size_t message_size = 257;

[[noreturn]] void fail(const std::string& reason) {
    std::printf("ERROR %s\n", reason.c_str());
    unsigned long code = 0;
    while ((code = ERR_get_error()) != 0) {
        char text[256];
        ERR_error_string_n(code, text, sizeof text);
        std::printf("ERROR openssl: %s\n", text);
    }
    std::fflush(stdout);
    std::exit(1);
}

void say(const std::string& line) {
    std::printf("%s\n", line.c_str());
    std::fflush(stdout);
}

void wait_for_line() {
    std::string line;
    if (!std::getline(std::cin, line)) fail("standard input ended before the next step");
}

struct Records {
    int sent_updates = 0;
    int received_updates = 0;
    int sent_acks = 0;
    int received_acks = 0;
    // Counted when the update of this side has been sent: an ACK after it acknowledges it.
    int received_acks_after_update = 0;
    int sent_acks_after_peer_update = 0;
};

Records records;

void on_message(int write_p, int version, int content_type, const void* buffer, std::size_t length, SSL*, void*) {
    if (version != DTLS1_3_VERSION) return;
    const char* direction = write_p ? ">>>" : "<<<";
    std::string name;
    if (content_type == SSL3_RT_ACK) {
        name = "ACK";
        if (write_p) {
            ++records.sent_acks;
            if (records.received_updates > 0) ++records.sent_acks_after_peer_update;
        } else {
            ++records.received_acks;
            if (records.sent_updates > 0) ++records.received_acks_after_update;
        }
    } else if (content_type == SSL3_RT_HANDSHAKE && length > 0) {
        const int type = static_cast<const unsigned char*>(buffer)[0];
        if (type == SSL3_MT_KEY_UPDATE) {
            name = "KeyUpdate";
            ++(write_p ? records.sent_updates : records.received_updates);
        } else if (type == SSL3_MT_NEWSESSION_TICKET) {
            name = "NewSessionTicket";
        } else {
            name = "Handshake " + std::to_string(type);
        }
    } else if (content_type == SSL3_RT_ALERT) {
        name = "Alert";
    } else {
        return;
    }
    std::printf("MSG %s %s\n", direction, name.c_str());
    std::fflush(stdout);
}

// Waits until the socket is readable or the engine's retransmission timer is due, then lets the engine handle
// its timers (a retransmission of a lost flight or KeyUpdate). The whole step is bounded by DEADLINE.
void wait_on(SSL* ssl, int fd, Clock::time_point deadline, const char* step) {
    const auto now = Clock::now();
    if (now >= deadline) fail(std::string(step) + " did not complete within 15 s");
    auto wait = std::chrono::duration_cast<std::chrono::microseconds>(deadline - now);
    timeval engine{};
    int infinite = 1;
    if (SSL_get_event_timeout(ssl, &engine, &infinite) && !infinite) {
        const auto due = std::chrono::seconds(engine.tv_sec) + std::chrono::microseconds(engine.tv_usec);
        if (due < wait) wait = due;
    }
    // Datagrams the engine has already read but not yet processed are not on the socket: do not wait for more.
    if (SSL_has_pending(ssl)) wait = std::chrono::microseconds(0);
    timeval limit{};
    limit.tv_sec = static_cast<long>(wait.count() / 1000000);
    limit.tv_usec = static_cast<long>(wait.count() % 1000000);
    fd_set readable;
    FD_ZERO(&readable);
#ifdef _WIN32
    FD_SET(static_cast<SOCKET>(fd), &readable);
    const int ready = ::select(0, &readable, nullptr, nullptr, &limit);
#else
    FD_SET(fd, &readable);
    const int ready = ::select(fd + 1, &readable, nullptr, nullptr, &limit);
#endif
    if (ready < 0) fail(std::string(step) + ": select failed");
    if (!SSL_handle_events(ssl)) fail(std::string(step) + ": SSL_handle_events failed");
}

// Runs OPERATION until it succeeds, waiting on the socket and the engine's timers while it wants to read or write.
template <typename Operation>
int drive(SSL* ssl, int fd, const char* step, Operation operation) {
    const auto deadline = Clock::now() + step_limit;
    for (;;) {
        ERR_clear_error();
        const int result = operation();
        if (result > 0) return result;
        const int error = SSL_get_error(ssl, result);
        if (error != SSL_ERROR_WANT_READ && error != SSL_ERROR_WANT_WRITE) {
            fail(std::string(step) + " failed (SSL_get_error " + std::to_string(error) + ")");
        }
        wait_on(ssl, fd, deadline, step);
    }
}

std::string padded(const std::string& name) {
    std::string text = name;
    text.resize(message_size - 1, ' ');
    return text + "\n";
}

void exchange(SSL* ssl, int fd, const std::string& ping, const std::string& pong) {
    const auto request = padded(ping);
    drive(ssl, fd, "writing ping", [&] { return SSL_write(ssl, request.data(), static_cast<int>(request.size())); });
    std::string answer;
    char buffer[2048];
    while (answer.size() < message_size) {
        const int read = drive(ssl, fd, "reading the answer",
                               [&] { return SSL_read(ssl, buffer, static_cast<int>(sizeof buffer)); });
        answer.append(buffer, static_cast<std::size_t>(read));
    }
    if (answer != padded(pong)) fail("the answer to " + ping + " is not " + pong);
    say("RECEIVED " + pong);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 6) {
        std::fprintf(stderr, "usage: neura_dtls_key_update_peer 127.0.0.1:PORT CA CERTIFICATE KEY SERVER-NAME\n");
        return 2;
    }
    const std::string endpoint = argv[1];
    const auto colon = endpoint.rfind(':');
    if (colon == std::string::npos || endpoint.substr(0, colon) != "127.0.0.1") {
        fail("the endpoint is not 127.0.0.1:PORT");
    }
    const int port = std::atoi(endpoint.c_str() + colon + 1);
    if (port <= 0 || port > 65535) fail("the endpoint's port is not 1 to 65535");

    if (BIO_sock_init() != 1) fail("BIO_sock_init failed");
    // BIO_socket returns -1 (INVALID_SOCKET) on failure; on Windows a SOCKET handle fits an int, as OpenSSL assumes.
    const int fd = BIO_socket(AF_INET, SOCK_DGRAM, 0, 0);
    if (fd == -1) fail("BIO_socket failed");
#ifdef _WIN32
    // A datagram sent while the relay's port is not open makes Windows fail the next receive with WSAECONNRESET
    // (the ICMP port-unreachable): turn that report off, as it says nothing about this association.
    BOOL report = FALSE;
    DWORD returned = 0;
    ::WSAIoctl(static_cast<SOCKET>(fd), SIO_UDP_CONNRESET, &report, sizeof report, nullptr, 0, &returned, nullptr,
               nullptr);
#endif
    in_addr loopback{};
    loopback.s_addr = htonl(INADDR_LOOPBACK);
    BIO_ADDR* peer = BIO_ADDR_new();
    const auto network_port = htons(static_cast<unsigned short>(port));
    if (!peer || !BIO_ADDR_rawmake(peer, AF_INET, &loopback, sizeof loopback, network_port)) {
        fail("BIO_ADDR_rawmake failed");
    }
    if (!BIO_connect(fd, peer, 0)) fail("connecting the datagram socket failed");
    if (!BIO_socket_nbio(fd, 1)) fail("BIO_socket_nbio failed");

    SSL_CTX* context = SSL_CTX_new(DTLS_client_method());
    if (!context) fail("SSL_CTX_new failed");
    if (!SSL_CTX_set_min_proto_version(context, DTLS1_3_VERSION) ||
        !SSL_CTX_set_max_proto_version(context, DTLS1_3_VERSION)) {
        fail("DTLS 1.3 is not available");
    }
    if (SSL_CTX_load_verify_locations(context, argv[2], nullptr) != 1) fail("cannot load the CA");
    if (SSL_CTX_use_certificate_chain_file(context, argv[3]) != 1) fail("cannot load the certificate");
    if (SSL_CTX_use_PrivateKey_file(context, argv[4], SSL_FILETYPE_PEM) != 1) fail("cannot load the key");
    SSL_CTX_set_verify(context, SSL_VERIFY_PEER, nullptr);
    SSL_CTX_set_msg_callback(context, on_message);

    SSL* ssl = SSL_new(context);
    if (!ssl) fail("SSL_new failed");
    if (!SSL_set_tlsext_host_name(ssl, argv[5]) || SSL_set1_dnsname(ssl, argv[5]) != 1) {
        fail("cannot set the server name");
    }
    BIO* bio = BIO_new_dgram(fd, BIO_NOCLOSE);
    if (!bio) fail("BIO_new_dgram failed");
    if (BIO_ctrl_set_connected(bio, peer) <= 0) fail("BIO_ctrl_set_connected failed");
    SSL_set_bio(ssl, bio, bio);

    drive(ssl, fd, "the handshake", [&] { return SSL_connect(ssl); });
    if (SSL_version(ssl) != DTLS1_3_VERSION) fail("the handshake did not negotiate DTLS 1.3");
    say("READY");
    wait_for_line();
    exchange(ssl, fd, "ping-one", "pong-one");

    wait_for_line();
    if (!SSL_key_update(ssl, SSL_KEY_UPDATE_REQUESTED)) fail("SSL_key_update failed");
    drive(ssl, fd, "sending the key update", [&] { return SSL_do_handshake(ssl); });
    say("KEYUPDATE");
    // Reads until this side's update is acknowledged; a lost update is sent again when the engine's timer is due.
    // No application data is expected meanwhile: the server answers only ping-two.
    const auto deadline = Clock::now() + step_limit;
    // The ACK may already have been processed while the update was sent.
    while (records.received_acks_after_update == 0) {
        char buffer[2048];
        ERR_clear_error();
        const int read = SSL_read(ssl, buffer, static_cast<int>(sizeof buffer));
        if (read > 0) fail("application data arrived during the key update");
        const int error = SSL_get_error(ssl, read);
        if (error != SSL_ERROR_WANT_READ && error != SSL_ERROR_WANT_WRITE) {
            fail("the key update failed (SSL_get_error " + std::to_string(error) + ")");
        }
        // The read may have processed the ACK without returning data.
        if (records.received_acks_after_update != 0) break;
        wait_on(ssl, fd, deadline, "the key update");
    }
    say("UPDATED");
    exchange(ssl, fd, "ping-two", "pong-two");
    if (records.received_updates == 0) fail("the server's reciprocal key update did not arrive");
    if (records.sent_acks_after_peer_update == 0) fail("the server's key update was not acknowledged");

    SSL_shutdown(ssl);
    SSL_free(ssl);
    SSL_CTX_free(context);
    BIO_ADDR_free(peer);
    BIO_closesocket(fd);
    say("RESULT ok");
    return 0;
}
