#include "server/service_replay.hpp"
#include "server/worker_mux.hpp"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>

namespace proof = neura::server::service_replay;
namespace trace = neura::nvm::parallel_trace;
namespace worker = neura::server::worker;
namespace nvm = neura::nvm;

void check(bool ok, const char* message) {
    if (!ok) {
        std::cerr << message << '\n';
        std::abort();
    }
}
template<typename Fn>
void invalid(Fn fn) {
    try {
        fn();
    } catch (const trace::InvalidCapture&) {
        return;
    }
    check(false, "invalid service capture was accepted");
}

int main(int argc, char** argv) {
    check(argc == 2, "expected compiled SDK mux-bodyless-app image");
    std::ifstream file(argv[1], std::ios::binary);
    const std::vector<std::uint8_t> image((std::istreambuf_iterator<char>(file)), {});
    check(!image.empty(), "could not read SDK App fixture");
    auto assigned = [](unsigned slot, std::string id, std::string target) {
        nvm::ServerRequest request;
        request.request_id = std::move(id);
        request.method = "GET";
        request.scheme = "http";
        request.target = std::move(target);
        return worker::encode_mux({{slot, 1}, worker::Direction::HostToWorker, 0,
                                   worker::FrameKind::Assign, worker::encode_assign(request)});
    };
    auto ended = [](unsigned slot) {
        return worker::encode_mux({{slot, 1}, worker::Direction::HostToWorker, 1, worker::FrameKind::BodyEnd, {}});
    };
    const auto alpha = assigned(0, "app-alpha", "/?alpha");
    const auto alpha_end = ended(0);
    const auto beta = assigned(1, "app-beta", "/?beta");
    const auto beta_end = ended(1);
    const auto a = proof::record(image, {alpha, alpha_end}, 256);
    const auto b = proof::record(image, {beta, beta_end}, 256);
    check(a.buffered_body == "/alpha" && b.buffered_body == "/beta", "request isolation failed");
    for (const auto& [identity, capture] : std::array{
             std::pair{proof::Identity{alpha, alpha_end}, &a}, std::pair{proof::Identity{beta, beta_end}, &b}}) {
        const auto replayed = proof::replay(image, identity, capture->trace, 256);
        check(capture->report.provider_boundaries == 2 && capture->report.real_adapter_calls == 2 &&
              replayed.provider_boundaries == 2 && replayed.real_adapter_calls == 0 &&
              replayed.response_intent == capture->report.response_intent, "replay repeated or changed App effects");
        check(proof::record(image, identity, 256).trace == capture->trace, "in-memory App recording was nondeterministic");
    }
    invalid([&] { (void)proof::replay(image, {beta, beta_end}, a.trace, 256); });
    invalid([&] { (void)proof::replay(image, {alpha, beta_end}, a.trace, 256); });
    invalid([&] { (void)proof::record(image, {alpha, alpha_end}, 24); });
    const auto wrong_id = assigned(0, "not-alpha", "/?alpha");
    invalid([&] { (void)proof::replay(image, {wrong_id, alpha_end}, a.trace, 256); });
    auto truncated = a.trace;
    truncated.pop_back();
    invalid([&] { (void)proof::replay(image, {alpha, alpha_end}, truncated, 256); });
    trace::Manifest manifest;
    std::copy_n(a.trace.begin() + 8, manifest.size(), manifest.begin());
    const auto decoded = trace::decode(a.trace, manifest, 256);
    trace::Journal changed(manifest, decoded.events.size());
    bool altered = false;
    for (const auto& event : decoded.events) {
        auto op = event.operation;
        if (!altered && op.kind == trace::Kind::answer && op.site == 2 && op.phase == 1 && op.object == 0) {
            // Keep envelope checksums valid but change the projected NWM2
            // request tuple's reserved scalar bits.
            op.result ^= 0x100;
            altered = true;
        }
        auto ticket = changed.reserve();
        check(ticket && ticket->commit([&]() noexcept { return op; }), "construct semantically corrupted archive");
    }
    check(altered && changed.finish(0), "archive tampered provider projection");
    invalid([&] { (void)proof::replay(image, {alpha, alpha_end}, changed.encode(), 256); });
    std::cout << "isolated SDK App replay: 2 requests, 4 exact provider boundaries replayed, 0 exchange calls\n";
}
