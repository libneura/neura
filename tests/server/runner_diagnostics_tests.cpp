#include "runner/runner.hpp"
#include "nvr/format.hpp"

#include <barrier>
#include <csignal>
#include <exception>
#include <iostream>
#include <stdexcept>
#include <thread>

namespace {

void check(bool success, const char* message) {
    if (!success) throw std::runtime_error(message);
}

neura::nvr::Image request_image() {
    using namespace neura::nvr;
    Image image;
    image.types = {{TypeKind::Void}, {TypeKind::Signed, 32}, {TypeKind::Text}, {TypeKind::Array, 0, 2}};
    image.constants = {{1, {17, 0, 0, 0}}};
    image.graphs = {Graph{}};
    Exit result;
    result.kind = ExitKind::Return;
    result.arguments = {{ValueKind::Constant, 1, 0}};
    Function entry;
    entry.parameter_count = 1;
    entry.result_type = 1;
    entry.frame_types = {3};
    entry.blocks.resize(1);
    entry.blocks[0].exits = {result};
    image.functions = {entry};
    image.entry = 0;
    return load(encode(image));
}

void separate_run_sinks() {
    using namespace neura;
    const auto image = request_image();

    // The ordinary CLI adapter must not be replaced by either local run.
    runner::TaskDumps foreground(std::nullopt);
#ifndef _WIN32
    check(std::raise(SIGQUIT) == 0, "could not request a foreground dump");
#endif
    std::barrier overlap(2);
    struct Run {
        nvm::TaskDumpRequest request;
        int count = 0;
        int status = -1;
        std::exception_ptr error;

        void execute(const nvr::Image& image, std::barrier<>& overlap) {
            try {
                request.requested = true;
                request.write = [this, &overlap](const std::string& dump) {
                    overlap.arrive_and_wait();
                    check(dump.empty(), "serial fixture reported tasks");
                    ++count;
                };
                runner::Host host({});
                runner::RunOptions options;
                options.limits.task_dump = &request;
                options.limits.tier = 0;
                status = runner::run(image, host, {}, options, "diagnostic fixture", 0);
            } catch (...) {
                error = std::current_exception();
            }
        }
    } a, b;
    std::jthread first([&] { a.execute(image, overlap); });
    std::jthread second([&] { b.execute(image, overlap); });
    first.join();
    second.join();
    for (auto& run : {&a, &b}) {
        if (run->error) std::rethrow_exception(run->error);
        check(run->status == 17 && run->count == 1 && !run->request.requested, "local dump escaped its run");
    }
#ifndef _WIN32
    check(foreground.request()->take_requested(), "local runs consumed a process signal");
    check(!foreground.request()->take_requested(), "same process signal consumed twice");
#endif
}

#ifndef _WIN32
volatile std::sig_atomic_t previous_called = 0;

void previous_handler(int) { previous_called = 1; }

void signal_scope() {
    auto prior = std::signal(SIGQUIT, previous_handler);
    check(prior != SIG_ERR, "could not set a prior signal handler");
    {
        neura::runner::TaskDumps foreground(std::nullopt);
        bool refused = false;
        try {
            neura::runner::TaskDumps conflict(std::nullopt);
        } catch (const std::logic_error&) {
            refused = true;
        }
        check(refused, "two adapters claimed the same process signals");
        for (int i = 0; i < 2; ++i) {
            check(std::raise(SIGQUIT) == 0 && foreground.request()->take_requested(),
                  "foreground signal was not delivered");
        }
        check(!previous_called, "old handler ran during ownership");
    }
    check(std::raise(SIGQUIT) == 0 && previous_called, "old disposition was not restored");
    std::signal(SIGQUIT, prior);
}
#endif

} // namespace

int main() {
    try {
        separate_run_sinks();
#ifndef _WIN32
        signal_scope();
#endif
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << "\n";
        return 1;
    }
    std::cout << "runner diagnostics checks passed\n";
}
