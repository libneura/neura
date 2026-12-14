// Noninstalled Linux pilot for genuinely independent request VMs.
#include "server/connection_lifecycle.hpp"
#include "server/http_listener.hpp"
#include "server/prepared_credited_ingress.hpp"
#include "server/process_confinement.hpp"

#include <atomic>
#include <csignal>
#include <iostream>
#include <thread>

namespace {
using namespace std::chrono_literals;
using namespace neura::server;
using Service=PreparedCreditedIngress;
using Clock=Service::Clock;
using Lifecycle=Service::Lifecycle;
using Gate=Lifecycle::Admission;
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
void empty(http::ResponseWriter& writer,int code) {
    if (writer.start(code,{},0)==http::StreamStatus::Ready) (void)writer.finish();
}
struct DiscardTransport {};

void report(std::string_view event,std::uint16_t port,Service& service,Gate& gate,std::string_view reason={}) {
    const auto pipe=service.snapshot();
    const auto owners=gate.snapshot();
    std::cout << "credited-isolated event=" << event << " port=" << port << " child=" << pipe.child
              << " profile=" << Service::Approval::role << " init=" << Service::Approval::initialization
              << " accepted=" << pipe.accepted << " retired=" << pipe.retired << " lost=" << pipe.lost
              << " occupied=" << pipe.occupied << " waiting=" << pipe.waiting_owners
              << " chunks=" << pipe.sent_chunks << " max_chunk=" << pipe.max_chunk
              << " transports=" << owners.transports << " requests=" << owners.requests
              << " canceled=" << pipe.canceled << " draining=" << owners.draining;
    if (!reason.empty()) std::cout << " result=" << reason;
    std::cout << std::endl;
}

int run(const char* image,std::string_view manifest) {
    setup_signals();
    confinement::disable_core_files();
    confinement::protect_host();
    const auto admission_ends=Clock::now()+Lifecycle::normal_lifetime;
    auto service=Service::prepare(Service::Approval::pin(image,manifest));
    const auto verified=service->snapshot();
    if (stopping.load() || Clock::now()>=admission_ends ||
        !Lifecycle::ready_to_bind({verified.child,std::nullopt,verified.waiting_owners,verified.occupied,verified.accepted}))
        return 1;

    const http::ListenEndpoint endpoint{std::string(Lifecycle::loopback),0,{}};
    const auto limits=Lifecycle::listener_limits();
    std::optional<http::ListenerSet> listener(std::in_place,std::span(&endpoint,1),limits);
    const auto port=listener->endpoints().front().port;
    const auto authority="127.0.0.1:"+std::to_string(port);
    struct Owner { std::shared_ptr<std::atomic<bool>> done; std::jthread thread; };
    Gate gate;
    std::stop_source close;
    std::atomic<bool> failed_owner=false;
    std::vector<Owner> owners;
    owners.reserve(Lifecycle::connections);
    struct ShutdownOwners {
        std::stop_source& source;
        ~ShutdownOwners() { source.request_stop(); }
    } close_first{close};
    std::size_t reports=0;
    report("ready",port,*service,gate);
    while (!stopping.load() && !failed_owner && Clock::now()<admission_ends && service->snapshot().child>0) {
        std::erase_if(owners,[](const Owner& owner){return owner.done->load();});
        if (inspect.exchange(false) && reports++<96) report("status",port,*service,gate);
        auto next=listener->accept_until(std::min(admission_ends,Clock::now()+10ms));
        if (next.status==http::AcceptStatus::Refused || next.status==http::AcceptStatus::Exhausted)
            std::this_thread::sleep_for(2ms);
        if (next.status!=http::AcceptStatus::Accepted) continue;
        auto connection=std::move(*next.connection);
        if (owners.size()>=Lifecycle::connections || !Lifecycle::eligible(connection)) continue;
        if (stopping.load() || Clock::now()>=admission_ends) gate.begin_drain();
        auto lease=gate.admit_transport();
        if (!lease) continue;
        auto done=std::make_shared<std::atomic<bool>>(false);
        owners.push_back({done,std::jthread([&,done,connection=std::move(connection),lease=std::move(*lease)]() mutable {
            try {
                (void)std::move(connection).serve_observed([&](const auto& head,auto& body,auto& writer,
                                                               auto deadline,const auto& disconnected) {
                    if (stopping.load() || Clock::now()>=admission_ends) gate.begin_drain();
                    bool have_authority=false;
                    for (const auto& h:head.headers) {
                        if (h.name=="host" && h.value==authority && !have_authority) have_authority=true;
                        else if (h.name!="content-length" && h.name!="accept" && h.name!="accept-encoding" &&
                                 h.name!="user-agent" && h.name!="content-type") { empty(writer,421); return; }
                    }
                    if (!have_authority) { empty(writer,421); return; }
                    auto own=lease.admit_request();
                    if (!own) { empty(writer,503); return; }
                    const auto result=service->serve_loopback(head,body,writer,Lifecycle::loopback,deadline,disconnected);
                    if (result==Service::Result::Disconnected && !writer.started()) throw DiscardTransport{};
                },close.get_token());
            } catch (const DiscardTransport&) {
                // No unrelated HTTP error after a dead unstarted transport.
            } catch (...) { failed_owner=true; }
            lease.close();
            done->store(true);
        })});
    }

    const auto cutoff=Clock::now()+Lifecycle::drain_window;
    gate.begin_drain();
    service->begin_drain(cutoff);
    listener.reset();
    const auto terminal=service->join(); // joins the exclusive process reaper
    const auto finish_by=cutoff+http::late_response_window;
    while (gate.snapshot().requests && Clock::now()<finish_by) std::this_thread::sleep_for(1ms);
    close.request_stop();
    owners.clear();
    const auto result=terminal==Service::Stop::Drained?"requests-drained-and-child-reaped":
                      terminal==Service::Stop::Forced?"forced-child-reap":"lost-child-reaped";
    report("exit",port,*service,gate,result);
    // Drained here means lane cleanup followed by reap, not exit(0).
    return terminal==Service::Stop::Drained && !failed_owner?0:1;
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
