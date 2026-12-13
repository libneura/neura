#include "provider_internal.hpp"

#include <algorithm>
#include <cstdint>
#include <utility>

// The hand-off of an accepted connection from the task that accepted it to the
// task that serves it (Std.Net.AcceptedConnection; docs/lang/Concurrency.md
// section 8.4). The library accepts with neura.net.accept and marks the new
// connection unadopted with neura.net.handoff.detach; the serving task claims
// it with neura.net.handoff.adopt. None of the three services overlaps, so
// each completes before the scheduler runs another task: two tasks that adopt
// the same connection are served in request order, and exactly one succeeds.
// The connection stays in the socket or TLS table throughout, so the end of
// the run closes it like any other, adopted or not. IDs are never reused
// within a run (next_socket and next_tls only grow), so a stale handle cannot
// reach a later connection.
namespace neura::nvm::provider {

namespace {

// The only kind of connection handed off: a TCP socket of `sockets`. A TLS
// connection is handed off before its handshake, as its TCP socket, so every
// other kind is invalid input.
constexpr std::int32_t kind_tcp = 0;

bool known_kind(std::int32_t kind) { return kind == kind_tcp; }

// Whether the TCP connection `id` is open.
bool open_connection(const StandardServices::Tables& tables, std::int32_t, std::int64_t id) {
    const auto found = tables.sockets.find(id);
    return found != tables.sockets.end() && !found->second.listener && !found->second.datagram &&
           !found->second.pipe && !found->second.raw;
}

} // namespace

void add_handoff_services(const Adder& add, StandardServices::Tables& tables, const Capabilities& capabilities) {
    auto* state = &tables;
    const auto* granted = &capabilities;

    // detach(kind, connection, listener): marks an open, accepted connection
    // as unadopted, counted against `listener`. A connection that is already
    // unadopted, or not open, is invalid input.
    add(signature("neura.net.handoff.detach", {int32(), int64(), int64()}, void_type()),
        [=](const HostRequest& request) {
            if (!granted->net) return denied();
            const auto kind = as_int32(request.arguments.at(0));
            const auto id = as_int64(request.arguments.at(1));
            const auto listener = as_int64(request.arguments.at(2));
            if (!known_kind(kind) || !open_connection(*state, kind, id)) return fail(host_error::invalid_input);
            if (!state->unadopted.emplace(std::pair{kind, id}, listener).second) return fail(host_error::invalid_input);
            return HostCompletion::ok();
        });

    // pending(kind, listener): the number of unadopted connections of `kind`
    // that `listener` accepted and that are still open.
    add(signature("neura.net.handoff.pending", {int32(), int64()}, int32()), [=](const HostRequest& request) {
        if (!granted->net) return denied();
        const auto kind = as_int32(request.arguments.at(0));
        const auto listener = as_int64(request.arguments.at(1));
        if (!known_kind(kind)) return fail(host_error::invalid_input);
        std::erase_if(state->unadopted, [&](const auto& entry) {
            return !open_connection(*state, entry.first.first, entry.first.second);
        });
        const auto count = std::ranges::count_if(state->unadopted, [&](const auto& entry) {
            return entry.first.first == kind && entry.second == listener;
        });
        return HostCompletion::ok(int32_value(static_cast<std::int32_t>(count)));
    });

    // adopt(kind, connection): claims an unadopted connection. Busy when the
    // connection is open but was already adopted; invalid input when it is
    // closed or was never handed off.
    add(signature("neura.net.handoff.adopt", {int32(), int64()}, void_type()), [=](const HostRequest& request) {
        if (!granted->net) return denied();
        const auto kind = as_int32(request.arguments.at(0));
        const auto id = as_int64(request.arguments.at(1));
        if (!known_kind(kind)) return fail(host_error::invalid_input);
        const auto found = state->unadopted.find(std::pair{kind, id});
        const bool open = open_connection(*state, kind, id);
        if (found == state->unadopted.end()) return fail(open ? host_error::busy : host_error::invalid_input);
        state->unadopted.erase(found);
        return open ? HostCompletion::ok() : fail(host_error::invalid_input);
    });
}

} // namespace neura::nvm::provider
