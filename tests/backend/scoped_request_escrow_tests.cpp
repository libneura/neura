#include "nvm/scoped_request_escrow.hpp"

#include <array>
#include <cstdint>
#include <iostream>
#include <limits>
#include <stdexcept>

namespace {
using neura::nvm::ScopedRequestEscrow;
using Mint = ScopedRequestEscrow::Mint;

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void full_window() {
    constexpr std::uint64_t hard = UINT64_MAX;
    ScopedRequestEscrow ledger(hard);
    auto used = hard - 20;
    require(!ledger.renew(used, 21, 1) && ledger.renew(used, 20, 4), "overflow in initial window");
    require(ledger.reserve(used, 1, 16) == Mint::Granted && ledger.reserve(used, 2, 1) == Mint::Capacity,
            "scope stole root reserve or exceeded the hard cap");
    require(!ledger.consume(used, 0, 5) && !ledger.consume(used, 2, 1) &&
            ledger.reserve(used, 1, 1) == Mint::Invalid && !ledger.renew(used, 20, 4),
            "stale owner, duplicate, or active renewal was accepted");
    require(ledger.consume(used, 1, 3), "request cannot spend three reserved steps");
    used += 3;
    require(ledger.consume(used, 0, 4), "service cannot spend its own reserve");
    used += 4;
    const auto held = ledger.snapshot(used);
    require(held.reserved == 13 && held.root == 0 && held.live == 1 &&
            held.charged == hard - 13 && held.window == hard, "exact spend accounting");
    require(ledger.release(1) && !ledger.release(1), "release reused an old scope");
    require(ledger.reserve(used, 2, 14) == Mint::Capacity && ledger.reserve(used, 2, 13) == Mint::Granted,
            "released credit included spent work");
    require(ledger.consume(used, 2, 13), "last hard-limit steps not spendable");
    used += 13;
    require(!ledger.renew(used, 1, 1) && ledger.release(2) &&
            !ledger.renew(used, 1, 1) && ledger.snapshot(used).charged == hard,
            "renewal reset lifetime charges or zero-left active scope was reusable");
}

void model() {
    constexpr std::uint64_t hard = 100'000;
    std::uint64_t random = 19;
    const auto draw = [&] {
        random = random * 6364136223846793005ULL + 1442695040888963407ULL;
        return random >> 32;
    };
    std::size_t accepted = 0, denials = 0, refunds = 0, renewals = 0;
    for (unsigned run = 0; run < 64; ++run) {
        ScopedRequestEscrow ledger(hard);
        std::array<std::uint64_t, 4> left{};
        std::array<bool, 4> live{};
        std::uint64_t spent = run, window = 0, service = 0;
        for (unsigned step = 0; step < 1024; ++step) {
            std::uint64_t reserved = 0;
            std::size_t owners = 0;
            for (std::size_t i = 0; i < left.size(); ++i) { reserved += left[i]; owners += live[i]; }
            const auto action = draw() % 5;
            const auto i = static_cast<std::size_t>(draw() % left.size());
            const auto amount = 1 + draw() % 28;
            if (action == 0) {
                const auto expected = live[i] || !window ? Mint::Invalid :
                    spent + service + reserved + amount <= window ? Mint::Granted : Mint::Capacity;
                require(ledger.reserve(spent, i + 1, amount) == expected, "admission diverged from independent model");
                if (expected == Mint::Granted) { live[i] = true; left[i] = amount; ++accepted; }
                if (expected == Mint::Capacity) ++denials;
            } else if (action == 1 || action == 2) {
                const auto permitted = action == 1 ? (live[i] && left[i] >= amount) : service >= amount;
                const auto scope = action == 1 ? i + 1 : 0;
                require(ledger.can_consume(spent, scope, amount) == permitted &&
                        ledger.consume(spent, scope, amount) == permitted, "charge diverged from independent model");
                if (permitted) {
                    if (action == 1) left[i] -= amount;
                    else service -= amount;
                    spent += amount;
                }
            } else if (action == 3) {
                require(ledger.release(i + 1) == live[i], "retirement diverged from independent model");
                if (live[i]) ++refunds;
                live[i] = false;
                left[i] = 0;
            } else {
                const auto credit = 23 + draw() % 40, root = 4 + draw() % 8;
                const auto expected = !owners && spent + credit <= hard;
                require(ledger.renew(spent, credit, root) == expected, "renewal diverged from independent model");
                if (expected) { window = spent + credit; service = root; ++renewals; }
            }
            reserved = 0;
            owners = 0;
            for (std::size_t j = 0; j < left.size(); ++j) { reserved += left[j]; owners += live[j]; }
            const auto seen = ledger.snapshot(spent);
            require(seen.hard == hard && seen.charged == spent && seen.window == window && seen.root == service &&
                    seen.reserved == reserved && seen.live == owners, "invalid ledger cut");
            require(!window || spent + service + reserved <= window, "hard conservation invariant");
        }
    }
    require(accepted && denials && refunds && renewals, "model did not exercise work");
    std::cout << "65536 modeled escrow actions; grants=" << accepted << " denials=" << denials
              << " returns=" << refunds << " renewals=" << renewals << '\n';
}
}

int main() {
    try { full_window(); model(); }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
