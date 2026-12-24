// Tests of the worker channel (src/server/worker_messages.cpp) over a real
// socket pair: the channel never blocks in send(2) or recv(2), so a host and
// a worker that both send at once finish, and a send to a peer that never
// reads ends at its deadline. On Windows the pair is platform::socket_pair's
// AF_UNIX pair, which the host makes for each worker there (W27).

#include "nvm/providers.hpp"
#include "server/worker_messages.hpp"
#include "server/sql_channel.hpp"

#include <chrono>
#include <future>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#ifdef _WIN32
#include "platform/windows.hpp"
#else
#include <fcntl.h>
#include <sys/socket.h>
#endif
#ifdef __linux__
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <sys/syscall.h>
#include <unistd.h>

// The channel's send(2), so that a test can cut a write at any byte: the
// sockets take `send_budget` bytes more and then fail; below zero, no limit.
std::atomic<long> send_budget{-1};
std::atomic<long> bytes_taken{0};

extern "C" ssize_t send(int descriptor, const void* data, std::size_t size, int flags) {
    if (const long budget = send_budget.load(); budget >= 0) {
        if (budget == 0) {
            errno = EPIPE;
            return -1;
        }
        size = std::min(size, static_cast<std::size_t>(budget));
        send_budget -= static_cast<long>(size);
    }
    const auto sent = ::syscall(SYS_sendto, descriptor, data, size, flags, nullptr, 0);
    if (sent > 0) bytes_taken += sent;
    return static_cast<ssize_t>(sent);
}
#endif

namespace {

using namespace neura::server::worker;
using namespace std::chrono_literals;

void check(bool condition, std::string_view message) {
    if (!condition) throw std::runtime_error(std::string(message));
}

// The in-process SQL answer must have the same byte limit as its wire
// encoding, including the nested tuple/list headers and failure detail.
void sql_answer_limit() {
    neura::nvm::SqlAnswer answer;
    answer.detail = "detail";
    auto& tuple = answer.completion.value.elements;
    tuple.resize(3);
    tuple[1].elements.resize(4);
    auto& blob = tuple[1].elements[2].bytes;
    const auto room = default_frame_bytes - frame_header_bytes - encode_sql_return(1, answer).size();
    for (const auto length : {room - 1, room, room + 1}) {
        blob.resize(length, 'x');
        const auto fits = encode_sql_return(1, answer).size() + frame_header_bytes <= default_frame_bytes;
        check(sql_return_fits(answer) == fits, "in-process SQL reply size differed from the channel");
    }
}

// The release of a lease the worker holds is posted once; every other call,
// a release of anything else included, waits for the host's answer.
void sql_release_is_posted() {
    using neura::nvm::HostValue;
    using neura::nvm::SqlOperation;
    int waited = 0;
    int posted = 0;
    bool open = true;
    bool acquires = true;
    ChannelSql sql(
        [&](const std::vector<std::uint8_t>& arguments, std::uint32_t&) {
            ++waited;
            neura::nvm::SqlAnswer answer;
            const bool acquire = arguments[0] == static_cast<std::uint8_t>(SqlOperation::Acquire);
            answer.completion = acquire && acquires
                ? neura::nvm::HostCompletion::ok(HostValue{7, {}, {}})
                : neura::nvm::HostCompletion::failed(HostValue{neura::nvm::host_error::invalid_input, {}, {}});
            answer.detail = answer.completion.success ? "" : "refused";
            const auto body = encode_sql_return(1, answer);
            return std::optional(std::vector<std::uint8_t>(body.begin() + 8, body.end()));
        },
        [&](const std::vector<std::uint8_t>& arguments) {
            if (!open) return false;
            check(arguments == encode_sql_arguments(SqlOperation::Release, {HostValue{7, {}, {}}}), "another call was posted");
            ++posted;
            return true;
        });
    const std::vector<HostValue> pool{HostValue{0, "main", {}}, HostValue{0, {}, {}}};
    const std::vector<HostValue> lease{HostValue{7, {}, {}}};
    check(!sql.call(SqlOperation::Release, lease).completion.success && posted == 0, "a lease never given was posted");
    check(sql.call(SqlOperation::Acquire, pool).completion.success, "the acquire failed");
    check(!sql.call(SqlOperation::Commit, lease).completion.success && posted == 0, "a commit was posted");
    check(sql.call(SqlOperation::Release, lease).completion.success && posted == 1 && waited == 3, "the release waited");
    check(!sql.call(SqlOperation::Release, lease).completion.success && posted == 1, "a second release was posted");
    open = false; // The response has ended: the host's silence has to show.
    check(sql.call(SqlOperation::Acquire, pool).completion.success, "the second acquire failed");
    const auto late = sql.call(SqlOperation::Release, lease);
    check(!late.completion.success && late.detail == "refused" && posted == 1, "a release that cannot be posted was lost");
    open = true;
    acquires = false;
    check(!sql.call(SqlOperation::Acquire, pool).completion.success, "the acquire did not fail");
    check(!sql.call(SqlOperation::Release, lease).completion.success && posted == 1, "a failed acquire gave a lease");
}

// A blocking socket pair, like the one the host makes for each worker.
// Its buffers are made small, as macOS's are (8 KiB), so every large frame
// fills them.
#ifdef _WIN32
std::pair<neura::platform::native_socket, neura::platform::native_socket> socket_pair() {
    std::error_code error;
    const auto pair = neura::platform::socket_pair(error);
    check(!error, "socket_pair failed");
    for (const auto socket : pair) {
        const int size = 8 * 1024;
        (void)::setsockopt(socket, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&size), sizeof size);
        (void)::setsockopt(socket, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&size), sizeof size);
    }
    return {pair[0], pair[1]};
}
#else
std::pair<int, int> socket_pair() {
    int pair[2];
    check(::socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0, "socketpair failed");
    for (const int descriptor : pair) {
        const int size = 8 * 1024;
        (void)::setsockopt(descriptor, SOL_SOCKET, SO_SNDBUF, &size, sizeof size);
        (void)::setsockopt(descriptor, SOL_SOCKET, SO_RCVBUF, &size, sizeof size);
    }
    return {pair[0], pair[1]};
}
#endif

WorkerIdentity identity() { return server_identity(ImageDigest{}); }

Hello hello(PeerRole role) {
    Hello value;
    value.role = role;
    value.identity = identity();
    return value;
}

// macOS ignores MSG_DONTWAIT on send(2) (it honours only a nonblocking
// socket there), so the channel must make its descriptor nonblocking.
#ifdef _WIN32
// Windows has neither MSG_DONTWAIT nor a way to read a socket's FIONBIO
// mode: a recv on an empty channel must fail with WSAEWOULDBLOCK at once. A
// channel that blocked would wait until its peer closes, after 5 s.
void descriptor_is_nonblocking() {
    const auto [host_end, worker_end] = socket_pair();
    const auto host = std::make_unique<Channel>(host_end, PeerRole::Host, identity());
    auto worker = std::make_unique<Channel>(worker_end, PeerRole::Worker, identity());
    const auto empty_recv = [](neura::platform::native_socket socket) {
        return std::async(std::launch::async, [socket] {
            char byte = 0;
            const int got = ::recv(socket, &byte, 1, 0);
            return got < 0 && ::WSAGetLastError() == WSAEWOULDBLOCK;
        });
    };
    auto host_read = empty_recv(host_end);
    auto worker_read = empty_recv(worker_end);
    const bool host_returned = host_read.wait_for(5s) == std::future_status::ready;
    const bool worker_returned = worker_read.wait_for(5s) == std::future_status::ready;
    worker.reset(); // Ends a recv of the host's that blocked.
    check(host_returned && host_read.get(), "the host's channel descriptor blocks");
    check(worker_returned && worker_read.get(), "the worker's channel descriptor blocks");
}
#else
void descriptor_is_nonblocking() {
    const auto [host_end, worker_end] = socket_pair();
    check(!(::fcntl(host_end, F_GETFL) & O_NONBLOCK), "the socket pair started nonblocking");
    Channel host(host_end, PeerRole::Host, identity());
    Channel worker(worker_end, PeerRole::Worker, identity());
    check(::fcntl(host_end, F_GETFL) & O_NONBLOCK, "the host's channel descriptor blocks");
    check(::fcntl(worker_end, F_GETFL) & O_NONBLOCK, "the worker's channel descriptor blocks");
}
#endif

// The worker streams 4 MB of response before it reads the 4 MB body the
// host sends, and the host reads the response only after the body
// (tests/server/server_host_test.py, /stream-first).
void both_send_at_once() {
    const auto [host_end, worker_end] = socket_pair();
    const auto deadline = Clock::now() + 20s;
    const std::vector<std::uint8_t> chunk(max_body_chunk_bytes, 'x');
    constexpr int chunks = 64;
    std::string worker_problem;
    std::thread worker_thread([&, worker_end = worker_end] {
        Channel channel(worker_end, PeerRole::Worker, identity());
        const auto run = [&]() -> std::string {
            if (channel.greet(hello(PeerRole::Worker), deadline) != Channel::Status::Ok) return "worker greeting";
            const auto assign = channel.receive(deadline);
            if (!assign || assign->kind != FrameKind::Assign) return "no Assign";
            channel.read_while_sending(true);
            if (channel.send(FrameKind::Head, encode_head({200, {}, -1}), deadline) != Channel::Status::Ok) {
                return "worker Head";
            }
            for (int n = 0; n < chunks; ++n) {
                if (channel.send(FrameKind::BodyChunk, chunk, deadline) != Channel::Status::Ok) return "worker body";
            }
            std::size_t received = 0;
            for (;;) {
                const auto frame = channel.receive(deadline);
                if (!frame) return "the request body ended early";
                if (frame->kind == FrameKind::BodyEnd) break;
                received += frame->body.size();
            }
            if (received != chunks * chunk.size()) return "the worker lost request body bytes";
            if (channel.send(FrameKind::BodyEnd, {}, deadline) != Channel::Status::Ok ||
                channel.send(FrameKind::Done, {}, deadline) != Channel::Status::Ok) {
                return "worker Done";
            }
            return {};
        };
        worker_problem = run();
    });
    Channel host(host_end, PeerRole::Host, identity());
    std::string host_problem;
    const auto run = [&]() -> std::string {
        if (host.greet(hello(PeerRole::Host), deadline) != Channel::Status::Ok) return "host greeting";
        neura::nvm::ServerRequest request;
        request.request_id = "r";
        request.method = "POST";
        request.target = "/stream-first";
        request.peer = "127.0.0.1";
        request.scheme = "http";
        request.body_length = -1;
        if (host.send(FrameKind::Assign, encode_assign(request), deadline) != Channel::Status::Ok) return "Assign";
        for (int n = 0; n < chunks; ++n) {
            if (host.send(FrameKind::BodyChunk, chunk, deadline) != Channel::Status::Ok) return "host body";
        }
        if (host.send(FrameKind::BodyEnd, {}, deadline) != Channel::Status::Ok) return "host BodyEnd";
        std::size_t received = 0;
        for (;;) {
            const auto frame = host.receive(deadline);
            if (!frame) return "the response ended early";
            if (frame->kind == FrameKind::Done) break;
            if (frame->kind == FrameKind::BodyChunk) received += frame->body.size();
        }
        if (received != chunks * chunk.size()) return "the host lost response bytes";
        return {};
    };
    host_problem = run();
    worker_thread.join();
    check(Clock::now() < deadline, "the exchange ran into its deadline");
    check(host_problem.empty(), host_problem);
    check(worker_problem.empty(), worker_problem);
}

// A send to a peer that never reads waits in poll, and ends at its deadline
// instead of sleeping in send(2).
void send_ends_at_deadline() {
    const auto [host_end, worker_end] = socket_pair();
    std::thread worker_thread([worker_end = worker_end] {
        Channel channel(worker_end, PeerRole::Worker, identity());
        (void)channel.greet(hello(PeerRole::Worker), Clock::now() + 10s);
        // Reads nothing more until the host has given up.
        std::this_thread::sleep_for(1500ms);
    });
    Channel host(host_end, PeerRole::Host, identity());
    check(host.greet(hello(PeerRole::Host), Clock::now() + 10s) == Channel::Status::Ok, "greeting");
    neura::nvm::ServerRequest request;
    request.request_id = "r";
    const auto started = Clock::now();
    const auto deadline = started + 300ms;
    Channel::Status status = host.send(FrameKind::Assign, encode_assign(request), deadline);
    const std::vector<std::uint8_t> chunk(max_body_chunk_bytes, 'y');
    for (int n = 0; n < 64 && status == Channel::Status::Ok; ++n) status = host.send(FrameKind::BodyChunk, chunk, deadline);
    const auto waited = Clock::now() - started;
    worker_thread.join();
    check(status == Channel::Status::TimedOut, "a send to a peer that never reads did not time out");
    check(waited < 1200ms, "a send to a peer that never reads outlived its deadline");
}

#ifdef __linux__
// The write of Assign and BodyEnd cut before each of its bytes and after the
// last: the request counts as assigned exactly from the last byte of the
// Assign frame on, so that no request a worker may run is given to another.
void cut_write_of_a_bodyless_request() {
    neura::nvm::ServerRequest request;
    request.request_id = "r";
    const auto assign = encode_assign(request);
    const auto attempt = [&](long budget, bool& assigned) {
        const auto [host_end, worker_end] = socket_pair();
        std::unique_ptr<Channel> worker;
        std::thread worker_thread([&, worker_end = worker_end] {
            worker = std::make_unique<Channel>(worker_end, PeerRole::Worker, identity());
            (void)worker->greet(hello(PeerRole::Worker), Clock::now() + 10s);
        });
        Channel host(host_end, PeerRole::Host, identity());
        check(host.greet(hello(PeerRole::Host), Clock::now() + 10s) == Channel::Status::Ok, "greeting");
        worker_thread.join();
        bytes_taken = 0;
        send_budget = budget;
        const auto status = host.send_without_body(assign, Clock::now() + 10s, assigned);
        send_budget = -1;
        return status;
    };
    bool assigned = false;
    check(attempt(-1, assigned) == Channel::Status::Ok && assigned, "an uncut write");
    const long whole = bytes_taken;
    // Two frame headers of one size around the payload of the Assign.
    const long assign_frame = static_cast<long>(assign.size()) + (whole - static_cast<long>(assign.size())) / 2;
    check(assign_frame > static_cast<long>(assign.size()) && assign_frame < whole, "frame sizes");
    for (long budget = 0; budget <= whole; ++budget) {
        const auto status = attempt(budget, assigned);
        const auto at = " with " + std::to_string(budget) + " of " + std::to_string(whole) + " bytes written";
        check(status == (budget == whole ? Channel::Status::Ok : Channel::Status::Failed), "status" + at);
        check(assigned == (budget >= assign_frame), "assigned" + at);
    }
}
#endif

} // namespace

int main() {
    try {
        sql_answer_limit();
        sql_release_is_posted();
        descriptor_is_nonblocking();
        both_send_at_once();
        send_ends_at_deadline();
#ifdef __linux__
        cut_write_of_a_bodyless_request();
#endif
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << "\n";
        return 1;
    }
    std::cout << "worker channel checks passed\n";
    return 0;
}
