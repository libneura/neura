#include "server/initialized_app_seed.hpp"
#include "nvr/names.hpp"

#include <fstream>
#include <iostream>

namespace {
using namespace neura;
using Seed = server::InitializedAppSeed;
using Policy = Seed::Policy;
using Run = server::RequestExecution;
using Dispatch = Run::Dispatch;

void check(bool success, const char* problem) {
    if (!success) throw std::runtime_error(problem);
}
template <class Action>
void refuses(Action action, std::string_view why) {
    try { action(); }
    catch (const std::exception& error) {
        if (std::string_view(error.what()).find(why) == std::string_view::npos)
            throw std::runtime_error("unexpected seeded App refusal: " + std::string(error.what()));
        return;
    }
    throw std::runtime_error("ineligible seeded App was admitted");
}

std::vector<std::uint8_t> read(const char* path) {
    std::ifstream file(path, std::ios::binary);
    check(static_cast<bool>(file), "could not open SDK seed fixture");
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>{}};
}

std::uint32_t initializer_function(const std::vector<std::uint8_t>& bytes) {
    // The fixture finds the ordinal by name; authority pins that ordinal
    // in the exact artifact and never trusts symbol-table provenance.
    const auto names = nvr::decode_names(nvr::load(bytes));
    check(names && std::ranges::count(names->functions, "startup_seed") == 1, "missing unique fixture seed function");
    return static_cast<std::uint32_t>(std::ranges::find(names->functions, "startup_seed") - names->functions.begin());
}

std::shared_ptr<server::BodylessAppExchange> exchange(std::string_view query) {
    nvm::ServerRequest request;
    request.method = "GET";
    request.scheme = "http";
    request.target = "/?" + std::string(query);
    return std::make_shared<server::BodylessAppExchange>(std::move(request), 512, 512);
}

void attempt(const Seed& seed, Policy policy, const Seed::Identity& identity) {
    (void)seed.make_request(policy, identity, exchange("stale"), Run::Limits{8, 200'000, 65'536}, [](auto) {});
}

std::int64_t expected_seed(std::int64_t config) {
    auto value = config - 8'589'934'592LL;
    for (std::int64_t i = 0; i < config; ++i) value += (i + config) % 97;
    return value;
}

void clone_requests(const Seed& seed, const Seed::Identity& identity) {
    auto dispatcher = std::make_shared<Dispatch>(2, nvm::ResourceBudget(nvm::ResourceBudget::unlimited()));
    struct Request {
        std::shared_ptr<server::BodylessAppExchange> exchange;
        std::optional<Dispatch::Id> id;
        unsigned turns = 0;
        bool completed = false;
    };
    std::array<Request, 3> requests;
    const std::array<std::string_view, 3> queries{"first", "peer", "later"};
    const auto admit = [&](std::size_t i) {
        auto& request = requests.at(i);
        request.exchange = exchange(queries[i]);
        auto run = seed.make_request(Policy::ExplicitPureSeed, identity, request.exchange,
            Run::Limits{8, 200'000, 65'536}, [&, i](auto event) {
                check(event && event->kind == nvm::Event::Kind::Completed && event->status == 0,
                      "seeded SDK request did not complete normally");
                requests[i].completed = true;
            });
        request.id = dispatcher->admit(run);
        check(request.id.has_value(), "dispatcher did not admit seeded App");
    };
    const auto turn = [&] {
        return dispatcher->run_one([&](Run& run, const auto& ticket, bool cancelled) {
            const auto found = std::ranges::find_if(requests, [&](const auto& r) { return r.id == ticket.id; });
            check(found != requests.end(), "seeded execution lost its admission identity");
            ++found->turns;
            return run.step(ticket, cancelled, dispatcher);
        });
    };
    const auto consume = [&](std::size_t i) {
        for (unsigned count = 0; !requests[i].completed && count < 25'000; ++count)
            check(turn(), "seeded request had no runnable continuation");
        check(requests[i].completed, "seeded request did not finish within its bound");
        const auto out = requests[i].exchange->take_response();
        const auto initial = expected_seed(identity.config);
        const auto final = initial + (i == 0 ? 10 : 40);
        check(out && out->status == 200 &&
              out->body == std::string(queries[i]) + ":1:" + std::to_string(initial) + ":" + std::to_string(final),
              "startup count or separate mutable global did not match its numeric seed");
    };
    admit(0);
    admit(1);
    check(turn() && turn() && requests[0].turns && requests[1].turns &&
          !requests[0].completed && !requests[1].completed,
          "fixture did not overlap actual request-isolate VMs");
    consume(0);
    consume(1);
    admit(2);
    consume(2);
    check(!turn(), "seeded request retained an obsolete VM continuation");
}
} // namespace

int main(int argc, char** argv) {
    try {
        check(argc == 7, "expected SDK App, pure seed, and four ineligible artifacts");
        const auto app = read(argv[1]);
        const auto pure = read(argv[2]);
        Seed::Identity key{Seed::digest(app), Seed::digest(pure), initializer_function(pure), 400, 1};
        const auto seed = Seed::capture(Policy::ExplicitPureSeed, key, app, pure);
        clone_requests(seed, key);

        auto next = key;
        next.config = 23;
        ++next.config_epoch;
        clone_requests(Seed::capture(Policy::ExplicitPureSeed, next, app, pure), next);
        refuses([&] { attempt(seed, Policy::ExplicitPureSeed, next); }, "stale initialized App seed");

        for (int field = 0; field != 5; ++field) {
            auto stale = key;
            switch (field) {
            case 0: ++stale.config; break;
            case 1: ++stale.config_epoch; break;
            case 2: stale.app[0] ^= 1; break;
            case 3: stale.initializer[0] ^= 1; break;
            case 4: ++stale.function; break;
            }
            refuses([&] { attempt(seed, Policy::ExplicitPureSeed, stale); }, "stale initialized App seed");
            if (field == 2 || field == 3)
                refuses([&] { (void)Seed::capture(Policy::ExplicitPureSeed, stale, app, pure); }, "approved pin");
        }

        for (int invalid = 0; invalid != 3; ++invalid) {
            auto entry = key;
            if (invalid == 0) ++entry.schema_version;
            if (invalid == 1) ++entry.runtime_revision;
            const auto policy = invalid == 2 ? Policy::Disabled : Policy::ExplicitPureSeed;
            refuses([&] { (void)Seed::capture(policy, entry, app, pure); }, "policy or compatibility revision");
            refuses([&] { attempt(seed, policy, entry); }, "policy or compatibility revision");
        }

        for (int i = 3; i != argc; ++i) {
            const auto ineligible = read(argv[i]);
            auto identity = key;
            identity.initializer = Seed::digest(ineligible);
            identity.function = initializer_function(ineligible);
            refuses([&] { (void)Seed::capture(Policy::ExplicitPureSeed, identity, app, ineligible); },
                    i == 5 ? "non-integer stack value" : "not an integer-only artifact");
        }
        auto excessive = key;
        excessive.config = 1'000'000;
        refuses([&] { (void)Seed::capture(Policy::ExplicitPureSeed, excessive, app, pure); }, "bounded completion");
        refuses([&] { (void)server::BodylessAppExchange::providers(nvr::load(app), exchange("legacy")); },
                "unsupported bodyless App provider");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
