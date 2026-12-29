#pragma once

#include "http_writer_mailbox_fixture.hpp"
#include "server/prepared_mux_worker.hpp"
#include "worker_exit_status.hpp"

#include <sys/wait.h>

// Included by the authenticated prepared host fixture after its Child harness.
// Drives real loopback HTTP/owned ResponseWriter and compiled SDK task permits.
namespace neura::testing {

template <class Child>
void prepared_detached_receipt_matrix(const server::worker::PreparedMuxImage& image) {
    using namespace std::chrono_literals;
    using Outcome = std::pair<int, std::string>;
    struct StopAdmission {
        Child& child;
        ~StopAdmission() { child.relay.begin_drain(); }
    };
    namespace tcp = http_writer_fixture;
    const auto demand = [](bool condition, const char* what) {
        if (!condition) throw std::runtime_error(what);
    };
    const auto counts = [&](const Child& child, unsigned assigned, unsigned retired) {
        demand(child.relay.drain_acked && child.relay.assigned == assigned && child.relay.retired == retired &&
               child.mailbox->active() == 0, "prepared detached routes leaked supervisor capacity");
    };
    sockaddr_in address{};
    auto listener = tcp::listen(address);
    std::vector<std::jthread> responders;
    const auto start = [&](Child& child, std::string_view target, std::chrono::milliseconds timeout = 1200ms) {
        return tcp::connect(address, listener.value, target, child.mailbox, responders, timeout);
    };
    const auto close_responders = [&](auto&... peers) {
        (platform::close_socket(peers.take()), ...);
        // A readable HTTP reply does not imply the responder's writer has
        // detached yet. Wait for that ownership edge separately from reaping.
        for (auto& responder : responders) responder.join();
        responders.clear();
    };
    const auto retired_by = [&](const Child& child, unsigned count) {
        const auto deadline = server::worker::Clock::now() + 2s;
        while (child.relay.retired < count && server::worker::Clock::now() < deadline)
            std::this_thread::sleep_for(1ms);
        demand(child.relay.retired == count, "detached request never physically retired through NWM2");
    };
    // A responder gives its place in the mailbox back after its client has read
    // the reply. A request that needs that place starts only once it is free.
    const auto detached = [&](const Child& child, std::size_t held = 0) {
        const auto deadline = server::worker::Clock::now() + 2s;
        while (child.mailbox->active() > held && server::worker::Clock::now() < deadline)
            std::this_thread::sleep_for(1ms);
        demand(child.mailbox->active() == held, "an answered request kept its place in the mailbox");
    };

    {
        Child child(image);
        StopAdmission close_child{child};
        auto held = start(child, "/?external-hold");
        auto witness = start(child, "/?external-witness");
        demand(tcp::reply(witness.value) == Outcome{200, "external-witness:11"},
               "authenticated child did not prove a live queued deadline receipt");
        demand(tcp::reply(held.value) == Outcome{504, {}},
               "deadline converted a previously queued completion into a response");
        retired_by(child, 2);
        detached(child);
        {
            auto next = start(child, "/?external-reuse");
            demand(tcp::reply(next.value) == Outcome{200, "external-reuse:12"},
                   "stale deadline receipt changed state or stole the only physical slot");
        }
        detached(child);
        {
            auto reset = start(child, "/?external-hold", 4s);
            auto peer = start(child, "/?external-witness", 3s);
            demand(tcp::reply(peer.value) == Outcome{200, "external-witness:13"},
                   "second queued receipt prevented another live scope");
            const linger immediate{1, 0};
            demand(::setsockopt(reset.value, SOL_SOCKET, SO_LINGER, &immediate, sizeof(immediate)) == 0,
                   "could not reset the live held HTTP connection");
        }
        retired_by(child, 5);
        detached(child);
        auto tail = start(child, "/?external-reuse-after-reset");
        demand(tcp::reply(tail.value) == Outcome{200, "external-reuse-after-reset:14"},
               "disconnect let a stale queued child completion reach reused scope");
        child.exited(true);
        close_responders(held, witness, tail);
        counts(child, 6, 6);
        demand(::waitpid(child.original_pid, nullptr, WNOHANG) == -1 && errno == ECHILD,
               "finite drain did not reap its authenticated child");
    }
    {
        Child child(image);
        StopAdmission close_child{child};
        auto held = start(child, "/?external-hold");
        auto witness = start(child, "/?external-witness");
        demand(tcp::reply(witness.value) == Outcome{200, "external-witness:11"},
               "drain control did not start with an authenticated queued receipt");
        child.relay.begin_drain();
        auto rejected = start(child, "/?external-fresh");
        demand(tcp::reply(rejected.value).first == 503,
               "supervisor accepted another route after stopping admission");
        demand(tcp::reply(held.value).first == 504, "drain extended or committed the held scope's deadline");
        child.exited(true);
        close_responders(held, witness, rejected);
        counts(child, 2, 2);
    }
    {
        Child doomed(image);
        StopAdmission close_doomed{doomed};
        auto held = start(doomed, "/?external-hold", 4s);
        auto witness = start(doomed, "/?external-witness", 3s);
        demand(tcp::reply(witness.value) == Outcome{200, "external-witness:11"},
               "child-loss control did not prove a real queued receipt before fault");
        detached(doomed, 1);
        auto trigger = start(doomed, "/?trap");
        demand(tcp::reply(trigger.value).first == 502, "trapped request escaped the failed authenticated child");
        // Observe the reaping edge without stealing waitpid from the owner
        // reactor, and before joining that reactor or consuming the second 502.
        siginfo_t child_status{};
        demand(::waitid(P_PID, static_cast<id_t>(doomed.original_pid), &child_status,
                        WEXITED | WNOWAIT | WNOHANG) == -1 && errno == ECHILD,
               "an HTTP 502 escaped before the failed child was reaped");
        demand(tcp::reply(held.value).first == 502, "queued receipt escaped during loss of the authenticated child");
        doomed.exited(false);
        neura::testing::expect_trapped_worker(doomed.original_pid, "/?trap beside a queued receipt");
        close_responders(held, witness, trigger);
        demand(doomed.mailbox->active() == 0, "failed child retained host capacity after response detach");

        Child replacement(image);
        StopAdmission close_replacement{replacement};
        auto next = start(replacement, "/?external-fresh");
        demand(tcp::reply(next.value) == Outcome{200, "external-fresh:11"},
               "new authenticated process inherited stale physical work or App state");
        replacement.exited(true);
        close_responders(next);
        counts(replacement, 1, 1);
    }
}

} // namespace neura::testing
