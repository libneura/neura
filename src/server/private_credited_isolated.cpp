// Noninstalled Linux pilot for genuinely independent request VMs.
#include "server/prepared_credited_http_host.hpp"
#include "server/process_confinement.hpp"

#include <atomic>
#include <csignal>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace {
using namespace neura::server;
static_assert(std::atomic<bool>::is_always_lock_free);
std::atomic<bool> stopping{false},inspect{false};

void signal_handler(int sig) noexcept {
    (sig==SIGUSR1?inspect:stopping).store(true,std::memory_order_relaxed);
}
void setup_signals() {
    struct sigaction action{};
    action.sa_handler=signal_handler;
    if (::sigemptyset(&action.sa_mask)) throw std::runtime_error("could not initialize private runner signal mask");
    for (const auto sig:{SIGTERM,SIGINT,SIGUSR1})
        if (::sigaction(sig,&action,nullptr)) throw std::runtime_error("could not install private runner signals");
    // No SIGCHLD handler: PreparedMuxProcess owns the exact child.
}
int run(const char* image,std::string_view manifest) {
    setup_signals();
    confinement::disable_core_files();
    confinement::protect_host();
    const auto window=PrivateCreditedHttpHost::Window::begin();
    auto approval=PreparedCreditedIngress::Approval::pin(image,manifest);
    return PrivateCreditedHttpHost::run(std::move(approval),window,{stopping,inspect},std::cout);
}
} // namespace

int main(int argc,char** argv) {
    try {
        if (argc>1 && std::string_view(argv[1])==worker::PreparedMuxProcess::command) {
            if (argc!=6 || std::string_view(argv[5])!=worker::PreparedMuxProcess::credited_ingress_role)
                throw std::invalid_argument("wrong private credited runner child role");
            return worker::run_prepared_credited_ingress(argc,argv);
        }
        if (argc!=4 || std::string_view(argv[1])!="--trusted-credited-isolated")
            throw std::invalid_argument("expected --trusted-credited-isolated APPROVAL IMAGE");
        if (!worker::PreparedMuxProcess::spawn_supported()) return 77;
        return run(argv[3],argv[2]);
    } catch (const std::exception& e) {
        std::cerr << "private credited isolated service: " << e.what() << '\n';
        return 1;
    }
}
