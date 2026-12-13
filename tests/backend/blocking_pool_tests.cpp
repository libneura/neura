#include "nvm/blocking_pool.hpp"
#include "nvm/driver.hpp"

#include <atomic>
#include <chrono>
#include <iostream>
#include <semaphore>
#include <thread>
#include <vector>

namespace {
using namespace neura::nvm;
using namespace std::chrono_literals;
using Admission = BlockingPool::Admission;
using Outcome = BlockingPool::Outcome;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

template<typename Ready>
void until(Ready ready) {
    const auto limit = BlockingPool::Clock::now() + 2s;
    while (!ready()) {
        check(BlockingPool::Clock::now() < limit, "test wait expired");
        std::this_thread::sleep_for(1ms);
    }
}

std::binary_semaphore entered{0}, release{0};
std::atomic<unsigned> invoked{0};
HostCompletion paused(HostValue input) {
    entered.release();
    if (!release.try_acquire_for(3s)) throw std::runtime_error("test gate expired");
    return HostCompletion::ok(std::move(input));
}
HostCompletion echo(HostValue input) {
    ++invoked;
    return HostCompletion::ok(std::move(input));
}
HostCompletion exception(HostValue) { throw std::runtime_error("test provider exception"); }

class Clock final : public TaskClock {
public:
    std::int64_t now() override { return 0; }
    void wait_until(std::int64_t) override {}
};

Outcome outcome(const BlockingPool::Ticket& ticket) {
    const auto result = ticket.take();
    check(result.has_value(), "terminal result missing");
    return result->outcome;
}

void bounded_and_cancelled() {
    BlockingPool file(1, 2), dns(1, 1);
    auto active = *file.submit(paused, {1, {}, {}}).ticket;
    check(entered.try_acquire_for(2s), "first worker never started");
    auto cancelled = *file.submit(echo, {2, {}, {}}).ticket;
    auto expired = *file.submit(echo, {3, {}, {}}, BlockingPool::Clock::now() + 10ms).ticket;
    check(file.submit(echo, {}).status == Admission::Full, "queue overcommitted");
    cancelled.cancel();
    check(outcome(cancelled) == Outcome::Cancelled && !cancelled.physically_finished(),
          "queue cancellation did not separate outcome from physical completion");

    auto isolated = *dns.submit(echo, {4, {}, {}}).ticket;
    Clock clock;
    PendingRequests pending(clock);
    PendingOperation operation;
    operation.wait_source = isolated.wait_source();
    operation.attempt = [isolated](bool cancelled) -> std::optional<HostCompletion> {
        if (cancelled) isolated.cancel();
        auto result = isolated.take();
        if (!result) return std::nullopt;
        check(result->outcome == Outcome::Completed, "independent work did not complete");
        return std::move(result->answer);
    };
    pending.add(1, std::move(operation), true);
    std::vector<PendingRequests::Done> done;
    until([&] { done = pending.poll(); return !done.empty(); });
    check(done.size() == 1 && done[0].completion.value.bits == 4, "bad completion routing");

    active.cancel();
    check(outcome(active) == Outcome::Cancelled && !active.physically_finished(),
          "active cancellation stopped the physical call or did not settle");
    std::optional<BlockingPool::Result> result;
    until([&] { result = expired.take(); return result.has_value(); });
    check(result->outcome == Outcome::Expired, "deadline did not win");
    release.release();
    until([&] { return active.physically_finished() && cancelled.physically_finished() && expired.physically_finished(); });
    check(!active.take() && !cancelled.take() && !expired.take(), "late answer was delivered");
    check(invoked == 1, "cancelled or expired queued call ran");
}

void shutdown_and_producers() {
    BlockingPool pool(1, 8);
    auto running = *pool.submit(paused, {51, {}, {}}).ticket;
    check(entered.try_acquire_for(2s), "second worker never started");
    std::vector<std::optional<BlockingPool::Ticket>> tickets(24);
    std::vector<std::jthread> submitters;
    std::atomic<unsigned> full{0};
    for (auto& slot : tickets) submitters.emplace_back([&pool, &slot, &full] {
        auto submission = pool.submit(echo, {});
        slot = std::move(submission.ticket);
        if (submission.status == Admission::Full) ++full;
    });
    submitters.clear();
    check(full == 16, "incorrect concurrent admission count");
    std::jthread first([&] { pool.shutdown(); });
    std::jthread second([&] { pool.shutdown(); });
    until([&] { return pool.submit(echo, {}).status == Admission::Stopped; });
    for (auto& ticket : tickets)
        if (ticket) check(ticket->physically_finished() && outcome(*ticket) == Outcome::Stopped,
                          "shutdown did not discard a queued request");
    check(!running.physically_finished(), "shutdown detached physical work");
    release.release();
    first.join();
    second.join();
    running.cancel();
    auto result = running.take();
    check(running.physically_finished() && result && result->outcome == Outcome::Completed &&
          result->answer && result->answer->value.bits == 51,
          "published completion did not win cancellation");
}

void errors() {
    BlockingPool pool(1, 1);
    check(pool.submit(nullptr, {}).status == Admission::Invalid, "null work accepted");
    check(pool.submit(echo, {}, BlockingPool::Clock::now() - 1s).status == Admission::Expired,
          "expired submission admitted");
    auto failure = *pool.submit(exception, {}).ticket;
    until([&] { return failure.physically_finished(); });
    check(outcome(failure) == Outcome::WorkerFailure, "worker exception not reported");
    auto healthy = *pool.submit(echo, {}).ticket;
    until([&] { return healthy.physically_finished(); });
    check(outcome(healthy) == Outcome::Completed, "worker could not recover");
}
} // namespace

int main() {
    try {
        bounded_and_cancelled();
        shutdown_and_producers();
        errors();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
