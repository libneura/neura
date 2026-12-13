#include "nvm/parallel_channel.hpp"

#include <algorithm>
#include <array>
#include <barrier>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <thread>

namespace {

using Channel = neura::nvm::experimental::ParallelChannel;
using Status = Channel::Status;

void expect(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void fifo_and_reuse() {
    Channel channel(1, 1, 3);
    expect(channel.send(11).status == Status::Sent, "initial buffer");
    const auto first = channel.send(22);
    const auto cancelled = channel.send(33);
    expect(first.status == Status::Pending && cancelled.status == Status::Pending, "queued senders");
    expect(channel.cancel(cancelled.ticket), "registered cancellation");
    expect(channel.take(cancelled.ticket).status == Status::Cancelled, "cancel settled");
    const auto last = channel.send(44);
    expect(last.status == Status::Pending, "reused waiter slot");
    expect(channel.take(cancelled.ticket).status == Status::Stale, "old ticket not redirected");
    expect(!channel.cancel(cancelled.ticket), "stale cancellation ignored");
    expect(channel.receive().value == 11, "buffer FIFO");
    expect(channel.take(first.ticket).status == Status::Sent, "served first sender");
    expect(channel.take(first.ticket).status == Status::Stale, "consume exactly once");
    expect(channel.receive().value == 22, "first sender refilled slot");
    expect(channel.close() && !channel.close(), "close idempotent");
    expect(channel.receive().value == 44, "closed channel still drains");
    expect(channel.receive().status == Status::Closed, "closed after drain");
    expect(channel.take(last.ticket).status == Status::Sent, "close cannot undo committed refill");
}

void receivers_and_limits() {
    Channel channel(2, 0, 2);
    Channel other(3, 0, 2);
    expect(channel.receive(false).status == Status::WouldBlock, "try-receive never registers");
    expect(channel.send(1, true, true).status == Status::Cancelled, "cancel only affects blocking outcome");
    const auto first = channel.receive();
    const auto second = channel.receive();
    expect(channel.receive().status == Status::WaitLimit, "wait budget enforced before registration");
    expect(other.take(first.ticket).status == Status::Stale, "ticket belongs to one channel");
    expect(channel.send(58, true, true).notified == first.ticket, "ready beats cancellation");
    expect(channel.send(91).notified == second.ticket, "receiver FIFO");
    expect(channel.receive().status == Status::WaitLimit, "unconsumed completions remain charged");
    const auto one = channel.take(first.ticket);
    const auto two = channel.take(second.ticket);
    expect(one.status == Status::Value && one.value == 58, "first receiver value");
    expect(two.status == Status::Value && two.value == 91, "second receiver value");
    const auto third = channel.receive();
    expect(channel.close(), "close");
    expect(channel.take(third.ticket).status == Status::Closed, "close selects parked receiver");
    expect(channel.send(0).status == Status::Closed, "closed send rejects");

    Channel buffer(5, 2, 1);
    expect(buffer.send(10).status == Status::Sent, "first buffered");
    expect(buffer.send(20).status == Status::Sent, "second buffered");
    const auto dropped = buffer.send(30);
    expect(dropped.status == Status::Pending, "sender behind full buffer");
    expect(buffer.close(), "close full buffer");
    expect(buffer.take(dropped.ticket).status == Status::Closed, "parked sender observes close");
    expect(buffer.receive().value == 10 && buffer.receive().value == 20,
           "drain only committed values in order");
    expect(buffer.receive().status == Status::Closed, "uncommitted send was never retained");
}

void three_way(bool sender_waits, std::size_t capacity, bool concurrent) {
    // Enumerate all serial orders, then exercise the same competing calls
    // from three real threads. Assertions are independent of their ordering.
    std::array order{0, 1, 2};
    do {
        Channel channel(4, capacity, 2);
        if (sender_waits && capacity)
            expect(channel.send(17).status == Status::Sent, "fill buffer ahead of sender");
        const auto parked = sender_waits ? channel.send(42) : channel.receive();
        expect(parked.status == Status::Pending, "waiter parked");
        Channel::Result match{Status::Stale};
        bool cancelled = false;
        const auto act = [&](int operation) {
            if (operation == 0) {
                match = sender_waits ? channel.receive(false) : channel.send(42, false);
            } else if (operation == 1) {
                cancelled = channel.cancel(parked.ticket);
            } else {
                channel.close();
            }
        };
        if (concurrent) {
            std::barrier start(4);
            std::jthread t1([&] { start.arrive_and_wait(); act(order[0]); });
            std::jthread t2([&] { start.arrive_and_wait(); act(order[1]); });
            std::jthread t3([&] { start.arrive_and_wait(); act(order[2]); });
            start.arrive_and_wait();
        } else {
            for (auto operation : order) act(operation);
        }

        const auto out = channel.take(parked.ticket);
        expect(channel.take(parked.ticket).status == Status::Stale, "one terminal take");
        expect(!channel.cancel(parked.ticket), "no second cancellation");
        expect((out.status == Status::Cancelled) == cancelled, "cancel linearized exactly once");
        const auto committed = sender_waits ? Status::Sent : Status::Value;
        expect(out.status == committed || out.status == Status::Cancelled || out.status == Status::Closed,
               "registered wait has a valid terminal outcome");
        if (!concurrent) {
            const auto expected = order[0] == 0 ? committed :
                order[0] == 1 ? Status::Cancelled : Status::Closed;
            expect(out.status == expected, "first eligible operation wins");
        }
        const bool sent = out.status == committed;
        const auto drained = channel.receive(false);
        int delivered = 0;
        for (const auto& result : {match, out, drained}) {
            if (result.status == Status::Value && result.value == 42) ++delivered;
        }
        // A buffered sender calling after cancellation may queue the value,
        // despite the cancelled receiver having permanently lost the race.
        const bool value_committed = sender_waits ? sent : match.status == Status::Sent;
        expect(delivered == static_cast<int>(value_committed), "committed value delivered exactly once");
        expect(channel.receive(false).status == Status::Closed, "queue fully drained after close");
    } while (std::next_permutation(order.begin(), order.end()));
}

} // namespace

int main() {
    try {
        fifo_and_reuse();
        receivers_and_limits();
        for (bool sender_waits : {false, true}) {
            for (std::size_t capacity : {0, 1}) {
                three_way(sender_waits, capacity, false);
                for (int repetition = 0; repetition < 20; ++repetition)
                    three_way(sender_waits, capacity, true);
            }
        }
        std::cout << "channel: 24 prescribed interleavings and 480 three-thread races passed\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
