#include "server/scoped_app_replay.hpp"

#include <algorithm>
#include <fstream>
#include <iostream>
#include <iterator>

namespace proof = neura::server::scoped_app_replay;
namespace trace = neura::nvm::parallel_trace;

void require(bool condition, const char* what) {
    if (!condition) throw std::runtime_error(what);
}

template<typename F> void reject(F fn) {
    try {
        fn();
    } catch (const trace::InvalidCapture&) {
        return;
    }
    throw std::runtime_error("scoped replay accepted a malformed or incomplete archive");
}

int main(int argc, char** argv) {
    try {
        require(argc == 2, "expected compiled SDK shared-heap App fixture");
        std::ifstream file(argv[1], std::ios::binary);
        const std::vector<std::uint8_t> image((std::istreambuf_iterator<char>(file)), {});
        require(!image.empty(), "could not load SDK scoped App fixture");
        constexpr unsigned capacity = 512;
        const auto first = proof::record(image, capacity);
        const auto second = proof::record(image, capacity);
        require(first.bytes == second.bytes && first.report == second.report &&
                proof::replay(image, first.bytes, capacity) == first.report,
                "new process-local registry domains changed scoped trace or workerless execution");
        require(first.report.scoped_requests == 3 && first.report.replies == 2 && first.report.timed_out == 1 &&
                first.report.cancelled_completions == 1 && first.report.peak_pending == 2,
                "did not exercise overlapping scopes, an observed timeout and live persistent state");

        trace::Manifest domain{};
        std::copy_n(first.bytes.begin() + 8, domain.size(), domain.begin());
        const auto archive = trace::decode(first.bytes, domain, capacity);
        std::vector<trace::Operation> events;
        std::array<unsigned, 5> stages{};
        std::size_t issue_index = 0, deadline_index = 0, cancellation_index = 0;
        for (const auto& [sequence, op] : archive.events) {
            events.push_back(op);
            if (op.kind != trace::Kind::scoped_receipt) continue;
            ++stages.at(op.phase);
            if (op.site == static_cast<unsigned>(trace::ScopedCall::permit) && op.input == 1) {
                if (op.phase == static_cast<unsigned>(trace::ReceiptStage::issued)) issue_index = sequence;
                if (op.phase == static_cast<unsigned>(trace::ReceiptStage::deadline)) deadline_index = sequence;
                if (op.phase == static_cast<unsigned>(trace::ReceiptStage::cancelled)) cancellation_index = sequence;
            }
        }
        require(stages == std::array<unsigned, 5>{8, 7, 1, 1, 3} &&
                issue_index && issue_index < deadline_index && deadline_index < cancellation_index,
                "typed exact receipt lifecycle not present");
        const auto& issue = events[issue_index];
        const auto& timeout = events[deadline_index];
        const auto& cancel = events[cancellation_index];
        require(issue.task == timeout.task && issue.task == cancel.task &&
                issue.object == timeout.object && issue.object == cancel.object &&
                issue.occurrence == timeout.occurrence && issue.occurrence == cancel.occurrence,
                "timeout/cancel borrowed a different task/scope/sequence");

        for (unsigned fault = 0; fault < 6; ++fault) {
            auto edited = events;
            if (fault == 0) ++edited[issue_index].task;
            if (fault == 1) ++edited[issue_index].object;
            if (fault == 2) ++edited[issue_index].occurrence;
            if (fault == 3) ++edited[issue_index].input;
            if (fault == 4) edited.erase(edited.begin() + deadline_index);
            if (fault == 5) std::swap(edited[deadline_index], edited[cancellation_index]);
            trace::Journal edited_archive(domain, edited.size());
            for (const auto& op : edited) {
                auto ticket = edited_archive.reserve();
                require(ticket && ticket->commit([&]() noexcept { return op; }), "could not form invalid semantic archive");
            }
            require(edited_archive.finish(0), "malformed semantic control failed to seal");
            reject([&] { (void)proof::replay(image, edited_archive.encode(), capacity); });
        }
        reject([&] { (void)proof::record(image, archive.events.size() - 1); });
        auto truncated = first.bytes;
        truncated.pop_back();
        reject([&] { (void)proof::replay(image, truncated, capacity); });
        auto other_image = image;
        other_image.front() ^= 1;
        reject([&] { (void)proof::replay(other_image, first.bytes, capacity); });
        std::cout << "shared-heap typed replay: " << first.report.scoped_requests << " requests, "
                  << first.report.peak_pending << " overlapping local receipts, " << first.report.replies << " replies, "
                  << first.report.timed_out << " synthetic timeout, " << first.report.logical_events
                  << " logical task events, " << first.report.dispatches
                  << " exact dispatches; no live providers or real clock\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
