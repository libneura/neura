#include "server/versioned_app_root.hpp"

#include <fstream>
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

int main(int argc, char** argv) {
    try {
        check(argc == 2, "expected SDK App image");
        service_checks(load(argv[1]));
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
