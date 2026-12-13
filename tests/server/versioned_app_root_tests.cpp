#include "server/versioned_app_root.hpp"

#include <barrier>
#include <fstream>
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <iostream>
#include <thread>

using namespace neura;
using namespace std::chrono_literals;
using Root = server::VersionedAppRoot;

void check(bool condition, const char* what) {
    if (!condition) throw std::runtime_error(what);
}

std::shared_ptr<const nvr::Image> load(const char* path) {
    std::ifstream input(path, std::ios::binary);
    check(static_cast<bool>(input), "cannot open SDK App image");
    const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>{});
    return std::make_shared<const nvr::Image>(nvr::load(bytes));
}

nvm::ServerRequest request(std::string_view query) {
    nvm::ServerRequest input;
    input.method = "GET";
    input.target = "/?" + std::string(query);
    input.scheme = "http";
    return input;
}

Root::Ticket enqueue(Root& root, std::string_view query, Root::Clock::time_point deadline = Root::Clock::now() + 2s) {
    auto ticket = root.admit(request(query), deadline);
    check(ticket.has_value(), "valid service scope not admitted");
    return *ticket;
}

void run(Root& root) {
    for (unsigned turn = 0; turn < 20000; ++turn) {
        if (!root.run_one()) return;
    }
    throw std::runtime_error("scoped SDK App did not finish in a bounded number of turns");
}

void stage(Root& root, const Root::Ticket& ticket) {
    for (unsigned turn = 0; turn < 1000; ++turn) {
        check(root.run_one(), "pending scope exited before staging selected mutation");
        if (root.staged(ticket)) return;
    }
    throw std::runtime_error("no selected-state mutation observed from real SDK App");
}

void reply(Root& root, const Root::Ticket& ticket, unsigned status, std::string_view bytes) {
    const auto outcome = root.take(ticket);
    check(outcome && outcome->result == Root::Result::Response && outcome->response &&
          outcome->response->status == status && outcome->response->body == bytes &&
          outcome->response->headers == nvm::HeaderPairs{{"Content-Type", "text/plain; charset=utf-8"}},
          "SDK App response changed or request-local App state leaked");
}

void reason(Root& root, const Root::Ticket& ticket, Root::Result result) {
    const auto outcome = root.take(ticket);
    check(outcome && outcome->result == result && !outcome->response, "wrong scoped App disposition");
}

constexpr auto queued = static_cast<unsigned>(nvm::RetainedResource::QueuedWork);
constexpr auto heap = static_cast<unsigned>(nvm::RetainedResource::HeapCells);
constexpr auto tasks = static_cast<unsigned>(nvm::RetainedResource::Tasks);

void service_checks(const std::shared_ptr<const nvr::Image>& image) {
    Root root(image, 10, {});
    auto rejected = request("credentials");
    rejected.headers.emplace_back("authorization", "blocked");
    check(!root.admit(rejected, Root::Clock::now() + 2s) &&
          !root.admit(request("expired"), Root::Clock::now() - 1ms) &&
          !root.admit(request(std::string(3000, 'x')), Root::Clock::now() + 2s),
          "invalid profile admitted a request");
    bool foreign_rejected = false;
    std::thread foreign([&] {
        try { (void)root.snapshot(); }
        catch (const std::logic_error&) { foreign_rejected = true; }
    });
    foreign.join();
    check(foreign_rejected, "service root allowed access from an unrelated owner");
    const auto first = enqueue(root, "one");
    const auto second = enqueue(root, "two");
    check(!root.admit(request("overflow"), Root::Clock::now() + 2s), "bounded service admission overshot");
    check(root.budget().retained[queued] == 2 && root.budget().retained[heap] == 2 * 65536 &&
          root.budget().retained[tasks] == 16, "scope resources not reserved before dispatch");
    run(root);
    check(root.budget().retained[queued] == 2 && !root.admit(request("writer-held"), Root::Clock::now() + 2s),
          "unconsumed responses relinquished their bounded admission slot");
    reply(root, first, 200, ":10:74");
    reason(root, second, Root::Result::Conflict);
    check(root.snapshot() == Root::Snapshot{1, 11}, "lost update or state published more than once");
    const auto third = enqueue(root, "three");
    check(!root.cancel(first), "old scope cancellation aliased reused admission slot");
    run(root);
    reply(root, third, 200, ":11:75");
    check(root.snapshot() == Root::Snapshot{2, 12}, "selected state did not persist on the next VM");

    const auto cancelled = enqueue(root, "cancelled");
    stage(root, cancelled);
    check(root.cancel(cancelled) && !root.cancel(cancelled), "cancellation did not revoke one active draft");
    run(root);
    reason(root, cancelled, Root::Result::Cancelled);

    const auto end = Root::Clock::now() + 50ms;
    const auto timed = enqueue(root, "timed", end);
    stage(root, timed);
    std::this_thread::sleep_until(end);
    run(root);
    reason(root, timed, Root::Result::Timeout);

    const auto failed = enqueue(root, "failed");
    run(root);
    reply(root, failed, 500, "request failed");
    check(root.snapshot() == Root::Snapshot{2, 12}, "cancelled, timed out, or failed scope published its draft");

    const auto plain = enqueue(root, "read");
    run(root);
    reply(root, plain, 200, ":12:76");
    check(root.snapshot() == Root::Snapshot{2, 12}, "read-only scope incremented the shared revision");

    const auto drained = enqueue(root, "drained");
    stage(root, drained);
    Root other(image, 99, {});
    const auto other_owner = enqueue(other, "read");
    check(!other.cancel(drained) && !root.cancel(other_owner), "scope identity crossed two service roots");
    root.begin_drain(Root::Clock::now());
    check(!root.admit(request("late"), Root::Clock::now() + 2s), "service kept admitting work after drain");
    run(root);
    reason(root, drained, Root::Result::Cancelled);
    run(other);
    reply(other, other_owner, 200, ":99:163");
    check(root.snapshot() == Root::Snapshot{2, 12} && root.budget().retained == nvm::ResourceAmounts{},
          "draining service leaked a request lease or published failed state");

    Root constrained(image, 123, {.execution = {8, 1, 65536, 4, 8, 32}});
    const auto exhausted = enqueue(constrained, "exhausted");
    run(constrained);
    reason(constrained, exhausted, Root::Result::Fault);
    check(constrained.snapshot() == Root::Snapshot{0, 123} && constrained.budget().retained == nvm::ResourceAmounts{},
          "step budget failure mutated service state or leaked quota");

    Root no_children(image, 7, {.execution = {32, 200000, 65536, 4, 1, 32}});
    const auto limited = enqueue(no_children, "child-limit");
    stage(no_children, limited);
    run(no_children);
    reason(no_children, limited, Root::Result::Fault);
    check(no_children.snapshot() == Root::Snapshot{0, 7} && no_children.budget().retained == nvm::ResourceAmounts{},
          "a spawned child bypassed the task cap or published a failed draft");

    auto restricted = std::make_shared<server::BodylessAppExchange>(request("verify-no-production"), 512, 512);
    try {
        (void)server::BodylessAppExchange::providers(*image, std::move(restricted));
        throw std::runtime_error("the installed request-isolated profile accepted internal service providers");
    } catch (const std::invalid_argument&) {}
}

using External = server::ScopedAppExternal;

External::Producer parked(Root& root, const Root::Ticket& ticket) {
    for (unsigned turns = 0; turns < 2000; ++turns) {
        if (auto producer = root.external_producer(ticket)) {
            check(root.staged(ticket), "external operation started before the scalar draft");
            check(!root.external_producer(ticket), "issued two physical producer handles for one scope");
            return std::move(*producer);
        }
        check(root.run_one(), "App did not reach the local external host request");
    }
    throw std::runtime_error("no detached external producer observed");
}

void publish(External::Producer producer, std::int64_t value) {
    External::Publish first = External::Publish::Closed, repeated = External::Publish::Closed;
    std::jthread outside([&] {
        first = producer.complete(value);
        repeated = producer.complete(value + 1);
    });
    outside.join();
    check(first == External::Publish::Queued && repeated == External::Publish::Duplicate,
          "physical producer did not publish exactly once");
}

bool ready(const Root& root) {
    pollfd wake{root.external_descriptor(), POLLIN, 0};
    const auto n = ::poll(&wake, 1, 0);
    check(n >= 0 && !(wake.revents & (POLLERR | POLLNVAL | POLLHUP)), "invalid external mailbox descriptor");
    return wake.revents & POLLIN;
}

void external_checks(const std::shared_ptr<const nvr::Image>& image) {
    try {
        Root ordinary(image, 0, {});
        throw std::runtime_error("default staging profile admitted external preview import");
    } catch (const std::invalid_argument&) {}

    Root root(image, 10, {}, true);
    const auto first = enqueue(root, "first"), second = enqueue(root, "second");
    const auto a = parked(root, first), b = parked(root, second);
    run(root); // Both VM scopes are parked, not merely issued.
    check(a.input() == 1010 && b.input() == 2010 && root.external_stats()->physical_pending == 2 && !ready(root) &&
          !root.take(first) && !root.take(second), "independent scalar completions not parked correctly");

    publish(b, 22);
    check(ready(root), "physical completion did not wake the owner");
    run(root);
    reply(root, second, 200, "10:22");
    check(!root.take(first) && root.snapshot() == Root::Snapshot{1, 11} && root.external_stats()->physical_pending == 1,
          "completion went to the wrong scope or lost physical credit");
    publish(a, 11);
    run(root);
    reason(root, first, Root::Result::Conflict);
    check(root.snapshot() == Root::Snapshot{1, 11} && root.external_stats()->completed == 2 &&
          !root.external_stats()->physical_pending && a.complete(444) == External::Publish::Closed,
          "conflicting scalar transaction leaked a physical receipt or committed late");

    const auto cancelled = enqueue(root, "cancelled");
    const auto stale = parked(root, cancelled);
    run(root);
    check(root.cancel(cancelled), "could not revoke first request");
    run(root);
    reason(root, cancelled, Root::Result::Cancelled);
    check(root.budget().retained == nvm::ResourceAmounts{} && root.external_stats()->physical_pending == 1,
          "logical cancellation returned physical credit prematurely");

    const auto replacement = enqueue(root, "replacement");
    const auto fresh = parked(root, replacement);
    run(root);
    publish(stale, 77);
    run(root);
    check(!root.take(replacement) && root.snapshot() == Root::Snapshot{1, 11} &&
          root.external_stats()->physical_pending == 1 && root.external_stats()->late == 1,
          "late receipt mutated the replacement or leaked its physical charge");
    publish(fresh, 88);
    run(root);
    reply(root, replacement, 200, "11:88");
    check(root.snapshot() == Root::Snapshot{2, 12}, "replacement scalar committed wrong revision");

    const auto latched = enqueue(root, "latched");
    const auto latched_result = parked(root, latched);
    run(root);
    publish(latched_result, 99);
    root.service_external(); // Physical result is accepted and app readiness latched, before an eligible turn.
    check(!root.external_stats()->physical_pending && !ready(root) && root.cancel(latched),
          "could not revoke an already latched completion");
    run(root);
    reason(root, latched, Root::Result::Cancelled);
    check(root.snapshot() == Root::Snapshot{2, 12}, "latched revoked result committed a draft");

    const auto due = Root::Clock::now() + 150ms;
    const auto expires = enqueue(root, "expires", due);
    const auto expired_result = parked(root, expires);
    run(root);
    std::this_thread::sleep_until(due);
    run(root);
    reason(root, expires, Root::Result::Timeout);
    check(root.external_stats()->physical_pending == 1, "deadline incorrectly reclaimed external credit");
    publish(expired_result, 111);
    run(root);
    check(root.external_stats()->late == 2 && !root.external_stats()->physical_pending &&
          root.snapshot() == Root::Snapshot{2, 12}, "late timed-out operation mutated state");

    const auto forced = enqueue(root, "drain");
    const auto dropped = parked(root, forced);
    const auto cutoff = Root::Clock::now() + 10ms;
    root.begin_drain(cutoff);
    check(!root.admit(request("after-drain"), Root::Clock::now() + 2s) &&
          root.external_stats()->draining && root.external_stats()->physical_pending == 1,
          "drain admitted work or prematurely reclaimed a physical receipt");
    const int descriptor = root.external_descriptor();
    std::this_thread::sleep_until(cutoff);
    run(root);
    reason(root, forced, Root::Result::Cancelled);
    check(root.budget().retained == nvm::ResourceAmounts{} && root.external_stats()->mailbox_closed &&
          root.external_stats()->closed == 1 && !root.external_stats()->physical_pending &&
          root.external_descriptor() == -1 && ::fcntl(descriptor, F_GETFD) < 0 && errno == EBADF &&
          dropped.complete(1234) == External::Publish::Closed && root.snapshot() == Root::Snapshot{2, 12},
          "finite drain did not release the real eventfd or invalidate physical work");
}

void independent_external_credit(const std::shared_ptr<const nvr::Image>& image) {
    Root root(image, 7, {.concurrent = 1}, true);
    auto aborted = enqueue(root, "aborted");
    const auto old = parked(root, aborted);
    check(root.cancel(aborted), "could not revoke physical-capacity fixture scope");
    run(root);
    reason(root, aborted, Root::Result::Cancelled);
    const auto busy = enqueue(root, "busy");
    run(root);
    reply(root, busy, 500, "external refused");
    check(root.snapshot() == Root::Snapshot{0, 7} && root.external_stats()->physical_pending == 1,
          "external quota refusal published a draft or lost physical debt");
    publish(old, 8);
    run(root);
    const auto again = enqueue(root, "again");
    const auto ready_again = parked(root, again);
    // The physical cutoff is finite even when the embedding owner
    // supplies an unbounded graceful-drain deadline.
    const auto before_drain = Root::Clock::now();
    root.begin_drain(Root::Clock::time_point::max());
    const auto physical_cutoff = root.external_stats()->cutoff;
    check(physical_cutoff && *physical_cutoff >= before_drain &&
          *physical_cutoff <= Root::Clock::now() + External::maximum_drain,
          "external drain accepted an unbounded physical deadline");
    publish(ready_again, 9);
    run(root);
    reply(root, again, 200, "7:9");
    check(root.snapshot() == Root::Snapshot{1, 8} && root.external_stats()->late == 1 &&
          !root.external_stats()->physical_pending, "graceful drain did not complete already admitted work");
}

void race_cutoff_with_physical_publication(const std::shared_ptr<const nvr::Image>& image) {
    for (unsigned turn = 0; turn < 12; ++turn) {
        Root root(image, 5, {.concurrent = 1}, true);
        const auto scope = enqueue(root, "race");
        const auto producer = parked(root, scope);
        run(root);
        const int descriptor = root.external_descriptor();
        std::barrier start(2);
        External::Publish result = External::Publish::Duplicate;
        std::jthread actor([&] {
            start.arrive_and_wait();
            result = producer.complete(41);
        });
        start.arrive_and_wait();
        root.begin_drain(Root::Clock::now());
        run(root);
        reason(root, scope, Root::Result::Cancelled);
        actor.join();
        check((result == External::Publish::Queued || result == External::Publish::Closed) &&
              root.snapshot() == Root::Snapshot{0, 5} && root.external_stats()->closed == 1 &&
              !root.external_stats()->physical_pending && ::fcntl(descriptor, F_GETFD) < 0 && errno == EBADF,
              "drain/publication race committed an aborted draft or leaked its physical route");
    }
}

int main(int argc, char** argv) {
    try {
        check(argc == 3, "expected scoped scalar and external SDK App images");
        service_checks(load(argv[1]));
        const auto external = load(argv[2]);
        external_checks(external);
        independent_external_credit(external);
        race_cutoff_with_physical_publication(external);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
