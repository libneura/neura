#include "nvm/parallel_select.hpp"

#include <algorithm>
#include <array>
#include <barrier>
#include <iostream>
#include <stdexcept>
#include <thread>

namespace {

using Domain = neura::nvm::experimental::ParallelSelect;
using Arm = Domain::Arm;
using Kind = Domain::Kind;
using Status = Domain::Status;
using Choice = Domain::Choice;
constexpr std::array<std::size_t, 2> rendezvous{0, 0};

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

void ready_rotation_and_replay() {
    constexpr std::array<std::size_t, 2> buffered{1, 1};
    Domain d(1, buffered, 1, 2);
    const std::array send{Arm{Kind::Send, 0, 10}, Arm{Kind::Send, 1, 20}};
    const std::array receive{Arm{Kind::Receive, 0}, Arm{Kind::Receive, 1}};
    const std::array invalid{Arm{Kind::Send, 1, 99}, Arm{Kind::Send, 4, 98}};
    check(d.select(invalid).choice.status == Status::Invalid, "validate all arms before first commit");
    check(d.select(send, 1, false, false, Choice{Status::Sent, 0}).choice.status == Status::Diverged,
          "replay cannot force a losing ready arm");
    check(d.select(receive, 0, true).choice.status == Status::Default,
          "neither invalid nor divergent attempt committed a value");
    check(d.select(send, 1, true, true, Choice{Status::Sent, 1}).choice == Choice{Status::Sent, 1},
          "ready arm wins before default and cancellation");
    check(d.select(receive, 0, true, false, Choice{Status::Value, 1, 30}).choice.status == Status::Diverged,
          "value mismatch cannot consume buffered result");
    check(d.select(receive, 0, true).choice == Choice{Status::Value, 1, 20}, "only winning send visible");
    check(d.select(receive, 1, true, true).choice == Choice{Status::Default, 2}, "default before cancellation");
    check(d.select(receive, 1, false, true).choice == Choice{Status::Cancelled, 1}, "rotate cancellation");
    check(d.close(0) && d.select(send, 0, true, true).choice == Choice{Status::Closed, 0},
          "closed is a ready outcome before default/cancellation");
}

void registrations() {
    Domain d(2, rendezvous, 1, 2);
    const std::array duplicate{Arm{Kind::Receive, 0}, Arm{Kind::Receive, 0}, Arm{Kind::Receive, 1}};
    const std::array send{Arm{Kind::Send, 0, 7}};
    const auto a = d.select(duplicate, 1);
    const auto b = d.select(duplicate);
    check(a.choice.status == Status::Pending && b.choice.status == Status::Pending, "registered duplicate arms");
    check(d.select(duplicate).choice.status == Status::Limit, "whole registration respects waiter limit");
    check(d.select(send).notified == a.ticket, "oldest registered waiter wins");
    check(d.take(a.ticket).choice == Choice{Status::Value, 0, 7}, "source-order duplicate position wins");
    check(d.take(a.ticket).choice.status == Status::Stale, "one take");
    check(!d.cancel(a.ticket), "stale cancellation cannot reach peer");
    check(d.close(1) && d.take(b.ticket).choice == Choice{Status::Closed, 2}, "close can win on alternate object");
    check(d.select(send, 0, true).choice.status == Status::Default, "losing arms removed from all objects");
    check(d.select(duplicate).choice == Choice{Status::Closed, 2}, "closed arm visible immediately");

    Domain both(3, rendezvous, 1, 1);
    const std::array self{Arm{Kind::Receive, 0}, Arm{Kind::Send, 0, 123}};
    const auto c = both.select(self);
    check(c.choice.status == Status::Pending, "a select cannot rendezvous with itself");
    check(both.close(0), "close both kinds");
    check(both.take(c.ticket).choice == Choice{Status::Closed, 1}, "close handles writers before readers");

    Domain timer(4, rendezvous, 1, 0);
    const std::array wait{Arm{Kind::Timer, 0}};
    check(timer.select(wait).choice.status == Status::Limit, "parking fails before arm publication");
    check(!timer.fire(0), "failed admission did not arm timer");
    check(timer.select(wait, 0, true).choice.status == Status::Default, "default arms timer once");
    check(timer.fire(0) && !timer.fire(0), "fire synthetic timer exactly once");
    check(timer.select(wait).choice == Choice{Status::Timeout, 0}, "fired timer stays ready");
}

void opposing_selects_and_refill() {
    Domain direct(6, rendezvous, 0, 2);
    const std::array writer{Arm{Kind::Send, 0, 15}, Arm{Kind::Send, 1, 42}};
    const std::array reader{Arm{Kind::Receive, 1}, Arm{Kind::Receive, 0}};
    const auto pending = direct.select(writer);
    const auto matched = direct.select(reader);
    check(matched.choice == Choice{Status::Value, 0, 42} && matched.notified == pending.ticket,
          "two multi-arm selectors commit one shared rendezvous");
    check(direct.take(pending.ticket).choice == Choice{Status::Sent, 1}, "pending writer knows winning arm");
    check(direct.select(reader, 0, true).choice.status == Status::Default, "writer's losing arm did not send");

    constexpr std::array<std::size_t, 2> buffered{0, 1};
    Domain buffer(7, buffered, 0, 2);
    check(buffer.select(std::span(writer).subspan(1)).choice == Choice{Status::Sent, 0}, "fill buffer");
    const std::array other{Arm{Kind::Send, 0, 90}, Arm{Kind::Send, 1, 51}};
    const auto queued = buffer.select(other, 1);
    check(buffer.select(reader).choice == Choice{Status::Value, 0, 42}, "old record before refill");
    check(buffer.take(queued.ticket).choice == Choice{Status::Sent, 1}, "refill commits parked select");
    check(buffer.close(1), "close with refilled buffer");
    check(buffer.select(reader).choice == Choice{Status::Value, 0, 51}, "close drains only the winning send");
    check(buffer.select(reader, 1, true).choice == Choice{Status::Closed, 0}, "losing channel has no value");
}

void arbitration(bool concurrent) {
    std::array order{0, 1, 2, 3};
    do {
        Domain d(5, rendezvous, 1, 2);
        const std::array armed{Arm{Kind::Receive, 0}, Arm{Kind::Timer, 0}, Arm{Kind::Receive, 1}};
        const std::array send{Arm{Kind::Send, 1, 94}};
        const auto wait = d.select(armed);
        check(wait.choice.status == Status::Pending, "wait armed all registrations");
        bool did_cancel = false;
        bool did_fire = false;
        Domain::Result sent{{Status::Invalid}};
        const auto act = [&](int action) {
            switch (action) {
            case 0: sent = d.select(send, 0, true); break;
            case 1: did_cancel = d.cancel(wait.ticket); break;
            case 2: d.close(0); break;
            case 3: did_fire = d.fire(0); break;
            }
        };
        if (concurrent) {
            std::barrier start(5);
            const auto race = [&](std::size_t index) {
                start.arrive_and_wait();
                act(order[index]);
            };
            std::jthread a(race, 0), b(race, 1), c(race, 2), e(race, 3);
            start.arrive_and_wait();
        } else {
            for (int action : order) act(action);
        }
        const auto got = d.take(wait.ticket).choice;
        const std::array outcomes{
            Choice{Status::Value, 2, 94}, Choice{Status::Cancelled, 0},
            Choice{Status::Closed, 0}, Choice{Status::Timeout, 1}};
        check(std::ranges::find(outcomes, got) != outcomes.end(), "exactly one legal outcome");
        if (!concurrent) check(got == outcomes[order[0]], "first transition wins prescription");
        check((got.status == Status::Value) == (sent.choice.status == Status::Sent), "value transfer and sender commit pair");
        check((got.status == Status::Cancelled) == did_cancel, "no cancellation after match/close/timer");
        check(did_fire, "registered timer remains armed even if it loses");
        check(d.take(wait.ticket).choice.status == Status::Stale, "notification cannot double-take outcome");
        check(d.select(send, 0, true).choice.status == Status::Default, "losing registrations removed");
    } while (std::next_permutation(order.begin(), order.end()));
}

} // namespace

int main() {
    try {
        ready_rotation_and_replay();
        registrations();
        opposing_selects_and_refill();
        arbitration(false);
        for (int pass = 0; pass < 10; ++pass) arbitration(true);
        std::cout << "select: 24 prescribed interleavings and 240 four-thread races passed\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
