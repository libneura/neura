#pragma once

#ifdef __linux__

#include "server/http_admission.hpp"
#include "server/http_listener.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace neura::server::http {

// Serves plain HTTP/1.1 connections from a fixed number of event loops, so an
// idle connection holds no thread and a busy one no context switch.
//
// Each loop (executor) waits for all its connections with one epoll
// descriptor. When a request's head is complete the loop's thread runs the
// handler itself, to the end of the response, before it serves another. Three
// things keep one request from holding up the others of its loop:
//
// - Before a wait inside a request (before_blocking()), its thread gives the
//   loop to a spare thread and goes on as the thread of that request alone.
// - A monitor takes the loop from a thread whose request has run for longer
//   than one to two `stall_ticks` while the loop has other work.
// - The loop serves the clients (addresses) that have complete requests in
//   turn, one request each, and each client's first come, first served. A
//   connection's next request goes behind the others, however many it has
//   pipelined. Between requests the loop looks for new ones at least every
//   quarter of a stall tick.
//
// The thread that lost its loop finishes its request, returns the connection
// to the loop and becomes a spare.
//
// With `request_stacks` each request runs on a stack of its own (x86-64). A
// wait that its caller can leave to the hook (a descriptor or an unpark(),
// platform/blocking_hook.hpp) then takes the request off the thread: the loop
// waits for it with everything else and goes on with other requests, and no
// thread is woken. The request goes on on the thread that owns the loop when
// the wait ends, which need not be the one it began on. A request that has
// called before_blocking() stays on its thread from there on.
//
// A connection that has been idle for a while, with no byte of its next request,
// costs only a small record: the input buffer, the decoder and what else a
// request needs belong to the loop, which lends them at the first byte of a
// head, takes them back a tenth of a second or two after the last response, and
// keeps a few for the next.
//
// With an Admission, a request is counted against its limits as soon as it
// could run, not when the loop comes to it: it holds a slot while it is queued,
// waits for one without a thread, or is answered 503.
//
// A loop that stays busy while another sleeps gives some of its connections
// to that one, between their requests, for good.
class Reactor {
public:
    // Runs one request as a Responder does; `peer` is the client's address.
    // It is called from many threads at once. An exception closes the
    // connection. The verdict is always Handler without an Admission.
    using Handler = std::function<void(const RequestHead&, RequestBody&, ResponseWriter&, ConnectionClock::time_point,
                                       const std::string& peer, Admission::Verdict)>;

    struct Options {
        std::size_t executors = 1;
        std::chrono::microseconds stall_tick{1000};
        Admission* admission = nullptr; // Outlives the reactor.
        bool request_stacks = false;    // Where RequestStack::supported().
    };

    // Counters since the start, and gauges, for /metrics and tests.
    struct Stats {
        std::size_t connections = 0;    // Held by the loops now.
        std::size_t exchanges = 0;      // Buffers and decoders for requests, those kept for the next ones included.
        std::size_t threads = 0;        // Loop owners, detached requests and spares.
        std::uint64_t handed_over = 0;  // Loops given away before a wait.
        std::uint64_t taken_over = 0;   // Loops the monitor took from a long request.
        std::uint64_t moved = 0;        // Connections a busy loop gave to a sleeping one.
        std::uint64_t suspended = 0;    // Waits that took a request off its thread.
    };

    // Throws std::system_error when a descriptor or thread cannot be created.
    Reactor(const Options& options, Handler handler);
    // Closes the connections and waits for the requests being served.
    ~Reactor();
    Reactor(const Reactor&) = delete;
    Reactor& operator=(const Reactor&) = delete;

    // Takes over a connection whose plain_http1() is true, with its S-4 slot.
    // Callable from any thread until destruction begins.
    void adopt(AcceptedConnection connection);

    Stats stats() const;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace neura::server::http

#endif // __linux__
