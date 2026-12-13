#include "nvm/driver.hpp"
#include "nvm/host.hpp"
#include "nvr/format.hpp"

#include <fstream>
#include <iostream>

namespace {
using namespace neura;
void need(bool value, const char* reason) {
    if (!value) throw std::runtime_error(reason);
}

// The fake local provider sees only copied host arguments/results. It
// does not receive a Heap, Execution, frame address, or suspended task.
class Provider final : public nvm::HostService {
public:
    explicit Provider(bool broken) : broken_(broken) {}
    bool overlapping() const override { return true; }
    const nvm::HostSignature& signature() const override { return sig_; }
    nvm::HostCompletion invoke(const nvm::HostRequest&) override {
        throw std::logic_error("ordinary provider must use pending completion");
    }
    std::variant<nvm::HostCompletion, nvm::PendingOperation> begin(const nvm::HostRequest& request) override {
        need(request.arguments.empty() && !request.callbacks && !requested_, "provider binding or pending lifecycle changed");
        requested_ = true;
        nvm::PendingOperation operation;
        operation.wait_source = nvm::ExternalWait{signal_};
        const auto broken = broken_;
        operation.attempt = [broken](bool cancelled) {
            if (cancelled) throw std::logic_error("unexpected provider cancellation");
            nvm::HostValue result;
            result.elements.push_back({0, std::string(192, 'A'), {}});
            nvm::HostValue parts;
            parts.elements.resize(18);
            for (auto& item : parts.elements) item.bytes = std::string(128, 'C');
            result.elements.push_back(std::move(parts));
            result.elements.push_back({broken ? 1u : 0u, std::string(19, 'Z'), {}});
            return nvm::HostCompletion::ok(std::move(result));
        };
        return operation;
    }
    void ready() { signal_->signal(); }

private:
    const bool broken_;
    bool requested_ = false;
    const std::shared_ptr<nvm::ExternalSignal> signal_ = std::make_shared<nvm::ExternalSignal>();
    const nvm::HostType text_{nvr::TypeKind::Text};
    const nvm::HostSignature sig_{"neura.test.h1.root_witness", 1, {},
        {nvr::TypeKind::Object, {text_, nvm::HostType{nvr::TypeKind::List, {text_}}, text_}},
        {nvr::TypeKind::Unsigned, 32}};
};

bool rejects_delivery(nvm::Execution& vm, std::uint64_t sequence, const nvm::HostCompletion& result) {
    try { vm.deliver(sequence, result); }
    catch (const std::logic_error&) { return true; }
    return false;
}
} // namespace

int main(int argc, char** argv) {
    try {
        need(argc == 3, "expected SDK image and test case");
        const std::string_view kind = argv[2];
        const bool broken = kind == "bad-response";
        std::ifstream input(argv[1], std::ios::binary);
        need(static_cast<bool>(input), "could not read SDK image");
        const auto image = nvr::load(std::vector<std::uint8_t>((std::istreambuf_iterator<char>(input)), {}));
        if (kind == "started") {
            nvm::RunLimits limits;
            limits.tier = 0;
            limits.jit = jit::Mode::Off;
            nvm::Execution forbidden(image, std::span<const std::string>{}, limits);
            throw std::logic_error("started-request image was not refused");
        }
        Provider provider(broken);
        nvm::HostRegistry registry;
        registry.add(provider);
        const auto bound = nvm::bind(image, registry);
        need(bound.services.size() == 1 && bound.services.front() == &provider, "fixture unexpectedly has another import");
        const std::vector<std::uint8_t> modes{1};
        nvm::RunLimits limits;
        limits.tier = kind == "wrong-tier" ? 2 : 0;
        limits.jit = jit::Mode::Off;
        limits.max_heap_cells = 5000;
        limits.host_modes = &modes;
        limits.host_scope_tracking = true;
        nvm::Execution vm(image, std::span<const std::string>{}, limits);
        auto request = vm.advance();
        need(request.kind == nvm::Event::Kind::HostRequest && request.overlapping && !request.started &&
             request.task != 0 && request.request.import == 0, "expected actual non-root ordinary HostWait");
        const auto seq = request.request.sequence;
        const auto scope = vm.scoped_host_request_scope(request.task, seq);
        need(scope != 0 && !vm.scoped_host_request_scope(0, seq) && !vm.scoped_host_request_scope(request.task, seq ^ 1),
             "stale host identity acquired managed conversion rights");

        nvm::SteadyTaskClock clock;
        nvm::PendingRequests pending(clock, nvm::IoBackend::Poll);
        pending.add(seq, bound.services.front()->begin(request.request), false);
        need(pending.poll().empty() && vm.advance().kind == nvm::Event::Kind::Waiting,
             "provider or scheduler crossed its pending boundary without readiness");
        need(rejects_delivery(vm, seq ^ 1, nvm::HostCompletion::ok()), "wrong sequence reached VM");
        provider.ready();
        auto done = pending.poll();
        need(done.size() == 1 && done.front().sequence == seq && done.front().completion.success &&
             pending.empty(), "provider completed zero or multiple times");
        const auto before = vm.collections();
        vm.deliver(seq, done.front().completion);
        const auto after = vm.collections();
        need(after > before, "no actual collection reentered host-value allocation");
        need(!vm.scoped_host_request_scope(request.task, seq) &&
             rejects_delivery(vm, seq, done.front().completion), "retired origin reused a completion");

        auto result = vm.advance();
        need(broken ? (result.kind == nvm::Event::Kind::Trapped &&
                       result.trap.kind == nvm::TrapKind::InvalidCompletion)
                    : (result.kind == nvm::Event::Kind::Completed && result.status == 0),
             "heap or join semantics changed during provider materialization");
        std::cout << "exact host-root case=" << kind << " steps=" << vm.steps() << " collections=" << vm.collections()
                  << " during=" << after - before << " peak=" << vm.peak_heap_cells() << '\n';
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
