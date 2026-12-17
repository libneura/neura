#ifdef NEURA_PRIVATE_LOOKUP_BRIDGE
#include "server/private_lookup_relay.hpp"
#include "server/scoped_lookup_child_bridge.hpp"
#include "server/reviewed_scoped_lookup_app.hpp"
#include "server/scoped_http_owner_exchange.hpp"
#include "util/sha256.hpp"
#include <sqlite3.h>
#include <future>
#include "lookup_prepared_fixture.hpp"
#include "lookup_prepared_overlap.hpp"
#include "lookup_http_owner.hpp"
#include "reviewed_lookup_worker_fixture.hpp"
#include "server/prepared_reviewed_lookup_child.hpp"
#include "server/prepared_reviewed_lookup_relay.hpp"
#include "reviewed_lookup_http_fixture.hpp"
#include "server/reviewed_lookup_supervisor.hpp"
#endif
#include "server/scoped_lookup_profile.hpp"
#include "server/scoped_lookup_wire.hpp"
#include "server/scoped_lookup_vm.hpp"
#include "server/scoped_stream_profile.hpp"

#include "nvr/format.hpp"

#include <fstream>
#include <iostream>
#include <iterator>



#ifdef NEURA_PRIVATE_LOOKUP_BRIDGE
namespace neura::server::private_lookup {
class OwnerProbe {
    static inline std::atomic<bool> read_, release_;
    static inline std::atomic<unsigned> reads_, exits_;
    static nvm::HostCompletion load(nvm::HostValue input) {
        // One witness per executor thread, even when it serves many jobs.
        struct OnExit { ~OnExit() { ++exits_; } };
        static thread_local OnExit witness;
        auto actual = read_catalog(std::move(input));
        ++reads_;
        read_ = true;
        if (!wait([] { return release_.load(); })) throw std::runtime_error("lookup fixture hold expired");
        return actual;
    }
public:
    template<class Check> static bool wait(Check predicate) {
        const auto bound = Owner::Clock::now() + std::chrono::seconds(2);
        do {
            if (predicate()) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        } while (Owner::Clock::now() < bound);
        return false;
    }
    static bool read() { return read_; }
    static unsigned reads() { return reads_; }
    static unsigned exits() { return exits_; }
    static void release() { release_ = true; }
    static ReviewedLookupHttp held_http(const worker::PreparedMuxImage& image,std::string catalog,std::string_view pin,
                                        reviewed_lookup_wire::Mode mode=reviewed_lookup_wire::Mode::Historical) {
        read_ = release_ = false;
        reads_ = 0;
        return ReviewedLookupHttp(image,std::move(catalog),pin,Owner::Clock::now()+std::chrono::seconds(1),
            [](std::uint64_t id,std::string bytes,std::string_view digest) {
                return Owner(id,std::move(bytes),digest,load);
            },mode);
    }
    static void hold_permit(ReviewedLookupHttp& http,std::optional<std::uint32_t> slot,bool after_commit=false) {
        if (after_commit) http.paused_grant_flush_slot_=slot;
        else http.paused_permit_slot_=slot;
    }
    static ReviewedLookupSupervisor supervised(worker::PreparedMuxImage image,std::string bytes,std::string pin,
                                                ReviewedLookupSupervisor::Policy policy={}) {
        read_ = release_ = false;
        reads_ = exits_ = 0;
        return ReviewedLookupSupervisor(std::move(image),std::move(bytes),std::move(pin),
            [](std::uint64_t id,std::string data,std::string_view digest) {
                return Owner(id,std::move(data),digest,load);
            },policy);
    }
    static Owner open(std::string bytes, std::uint64_t generation=1) {
        read_ = release_ = false;
        reads_ = 0;
        const auto pin = util::sha256_hex(bytes);
        return Owner(generation, std::move(bytes), pin, load);
    }
};
} // namespace neura::server::private_lookup
#endif

namespace neura::server {

class ScopedLookupVmProbe {
    using VM = ScopedLookupVm;
    using Clock = VM::Clock;
    using Op = VM::Op;

    static void require(bool ok, const char* message) {
        if (!ok) throw std::runtime_error(message);
    }
    static void advance(VM& vm, unsigned tries, auto observe) {
        for (unsigned turn = 0; turn < tries; ++turn) {
            const auto e = vm.advance();
            if (!e) continue;
            require(e->kind != nvm::Event::Kind::Trapped && e->kind != nvm::Event::Kind::Completed && !e->timer,
                    "receipt fixture stopped or used an unsupported timer");
            if (observe(*e)) return;
        }
        throw std::runtime_error("receipt fixture failed to progress within its deterministic turn bound");
    }
    static VM::Offer lookup(VM& vm) {
        const auto route = vm.enqueue("/?lookup", Clock::now() + std::chrono::seconds(2), "c");
        require(route.has_value(), "could not admit fixture route");
        (void)vm.assign_next();
        std::optional<VM::Offer> staged;
        advance(vm, 2048, [&](const auto& event) {
            if (vm.is(event, Op::Receive)) (void)vm.assign_next();
            else if (vm.is(event, Op::Permit)) require(vm.permit(), "authoritative lookup permit failed");
            else if (vm.is(event, Op::Lookup)) {
                staged = vm.stage_lookup();
                require(staged && staged->receipt.request == *route && staged->key == 7 && !vm.stage_lookup(),
                        "actual VM event did not mint exactly one scoped read");
                return true;
            }
            return false;
        });
        return *staged;
    }
    static void closed(VM& vm, VM::R::Key route) {
        if (auto done = vm.take(route)) {
            require(done->result == VM::R::Result::Cancelled, "logical cancellation did not retire route");
            return;
        }
        advance(vm, 2048, [&](const auto& event) {
            if (event.kind == nvm::Event::Kind::Cancel ||
                (event.kind == nvm::Event::Kind::HostRequest && !vm.is(event, Op::Receive)))
                throw std::runtime_error("unexpected host event after exact lookup cancellation (task " +
                                         std::to_string(event.task) + ")");
            const auto done = vm.take(route);
            if (!done) return false;
            require(done->result == VM::R::Result::Cancelled, "logical cancellation did not retire route");
            return true;
        });
    }

    static void observe_value(VM& vm, const VM::Offer& good) {
        advance(vm, 2048, [&](const auto& event) {
            if (vm.is(event, Op::Open)) {
                const auto& arg = event.request.arguments;
                require(arg.size() == 2 && arg[1].bits == 200 &&
                        vm.vm_.scoped_host_request_scope(event.task,event.request.sequence) == good.receipt.owner.scope,
                        "expected only in-memory diagnostic Open after lookup");
                // Test-only acknowledgement to observe application bytes;
                // no production output, writer lease, or HTTP success.
                vm.vm_.deliver(event.request.sequence, nvm::HostCompletion::ok());
            } else if (vm.is(event, Op::Chunk)) {
                const auto& arg = event.request.arguments;
                require(arg.size() == 2 && arg[1].bytes == "/?lookup:11:1:99:value:-42",
                        "actual SDK App did not observe exact signed value or cancellation isolation");
                return true;
            }
            return false;
        });
    }

public:
    static void test(ScopedLookupProfileV4 profile) {
        using State = VM::Return;
        VM vm(profile);
        const auto old = lookup(vm);
        auto mismatched = old;
        ++mismatched.receipt.owner.scope;
        require(vm.complete(mismatched, std::int64_t{9}) == State::Stale &&
                vm.cancel(old.receipt.request), "wrong scope consumed live receipt or cancel failed");
        advance(vm, 2048, [&](const auto& event) {
            if (event.kind != nvm::Event::Kind::Cancel) return false;
            require(event.sequence == old.receipt.sequence, "VM Cancel did not match exact lookup sequence");
            require(vm.consume_cancel(), "actual VM Cancel did not retire lookup event");
            return true;
        });
        require(!vm.take(old.receipt.request) && vm.complete(old, std::int64_t{9}) == State::Retired &&
                vm.complete(old, std::int64_t{9}) == State::Stale,
                "late Return gave a value to cancelled lookup or retired twice");
        closed(vm, old.receipt.request);

        const auto good = lookup(vm);
        require(vm.complete(old, std::int64_t{9}) == State::Stale &&
                vm.complete(good, std::int64_t{-42}) == State::Delivered &&
                vm.complete(good, scoped_lookup_wire::Error::Rejected) == State::Stale,
                "live lookup did not deliver exactly one checked signed result");
        observe_value(vm,good);
        // A separate fixture proves cancel after delivery without assuming
        // that cooperative cancellation undoes already committed VM work.
        VM after(std::move(profile));
        const auto race = lookup(after);
        require(after.complete(race, scoped_lookup_wire::Error::Busy) == State::Delivered &&
                after.cancel(race.receipt.request) &&
                after.complete(race, std::int64_t{12}) == State::Stale,
                "cancel after logical result allowed a replacement Return");
    }

#ifdef NEURA_PRIVATE_LOOKUP_BRIDGE


    class OverlapChild final : public worker::PreparedScopedFixture {
        using Writer=ScopedStreamLease;
        using FrameKind=worker::FrameKind;
        using Key=worker::MuxKey;
        using Bridge=ScopedLookupChildBridge;
        using Message=scoped_stream_wire::Message;
        struct Lane {
            Clock::time_point due{};
            std::string name, body;
            std::optional<ScopedAppStreams::Admission> route;
            std::optional<VM::R::Receipt> owner;
            std::optional<VM::Offer> lookup;
            struct Write { Writer::Offer offer; Message message; bool framed=false, sent=false; };
            std::optional<Write> write;
            std::optional<std::uint64_t> cancel_sequence;
            bool vm_cancelled=false, cancelled_return=false, aborted=false, report_head=false, report_end=false;
            std::uint32_t call=0;
            bool input=false, mark_sent=false, permitted=false, lookup_sent=false, finish=false, done=false, retired=false;
        };
    public:
        OverlapChild(int fd,std::shared_ptr<const nvr::Image> image,std::size_t count)
            : channel_(fd,worker::PeerRole::Worker),
              app_(std::move(image)) {
            require(count==worker::MuxClock::anchor_count,"overlap wrong anchor capacity");
        }
        int wake_descriptor() const override { return wake_.watch().descriptor(); }
        void check_ready(Clock::time_point deadline) override {
            require(app_.prepare_until(deadline),"overlap App did not park both exact Receive scopes before Ready");
        }
        bool run(Clock::time_point cutoff) override {
            using namespace lookup_overlap_fixture;
            cutoff=std::min(cutoff,Clock::now()+4s);
            bank_=anchors(channel_,cutoff,anchor_);
            while (Clock::now()<cutoff) {
                if (auto next=channel_.read()) input(*next);
                if (channel_.eof) {
                    if (!std::ranges::all_of(lanes_,[](const auto& lane){return lane.retired;})) return false;
                    if (!refused_live_drain_) return false;
                    const auto drained=app_.drain_idle_until(cutoff);
                    return drained==ReviewedScopedLookupApp::Drain::Completed &&
                           !app_.enqueue_stream(lanes_[0].name,cutoff,"c") &&
                           app_.drain_idle_until(cutoff)==ReviewedScopedLookupApp::Drain::Invalid;
                }
                (void)app_.assign_next();
                if (const auto e=app_.advance()) step(*e);
                for (auto& lane:lanes_) {
                    if (lane.route && !lane.owner) {
                        lane.owner=app_.last_assignment(lane.route->key);
                        if (lane.owner && !refused_live_drain_) {
                            require(app_.drain_idle_until(cutoff)==ReviewedScopedLookupApp::Drain::Busy,
                                    "reviewed idle drain accepted a live App request");
                            refused_live_drain_=true;
                        }
                    }
                }
                if (!channel_.socket.writing()) {
                    for (std::size_t i=0;i<lanes_.size();++i) {
                        const auto index=(cursor_+i)%lanes_.size();
                        if (output({static_cast<std::uint32_t>(index),1},lanes_[index])) {
                            cursor_=(index+1)%lanes_.size();
                            break;
                        }
                    }
                }
                channel_.write();
                for (std::uint32_t i=0;i<lanes_.size();++i) {
                    auto& lane=lanes_[i];
                    if (lane.done && !lane.retired && channel_.socket.retire({i,1})) lane.retired=true;
                }
                if (!channel_.socket.writing()) channel_.idle();
            }
            return false;
        }
    private:
        void input(const lookup_prepared_fixture::Pipe::Incoming& in) {
            using namespace lookup_overlap_fixture;
            auto& l=lanes_.at(in.key.slot);
            if (in.frame.kind==FrameKind::Assign) {
                const auto request=worker::decode_assign(in.frame.body);
                const auto before=Clock::now();
                const auto now=worker::MuxClock::now();
                require(l.name.empty() && request && request->kind==nvm::ServerRequest::request && request->method=="POST" &&
                        request->target==(in.key.slot==0?"/?lookup":"/?peer") && request->body_length==1 && in.deadline && now,
                        "overlap Assign was outside exact fixture");
                const auto due=worker::MuxClock::anchored_due(anchor_,*now,bank_,*in.deadline);
                require(due && *due>*now && *due-*now<=2'000'000'000ULL,"overlap Assign expired");
                l.due=before+std::chrono::nanoseconds(*due-*now);
                l.name=request->target;
            } else if (in.frame.kind==FrameKind::BodyChunk) {
                require(!l.name.empty() && l.body.empty() && !l.input && in.frame.body.size()==1 &&
                        in.frame.body[0]==static_cast<unsigned>('c'+in.key.slot),"overlap invalid staged body");
                l.body.push_back(static_cast<char>(in.frame.body[0]));
            } else if (in.frame.kind==FrameKind::BodyEnd) {
                require(!l.input && l.body.size()==1,"overlap incomplete input");
                l.input=true;
                l.route=app_.enqueue_stream(l.name,l.due,std::move(l.body));
                require(l.route && l.route->writer->claim_writer(),"overlap no independent writer route");
            } else if (in.frame.kind==FrameKind::Cancel) {
                require(in.key.slot==0 && l.lookup_sent && l.lookup && !l.cancel_sequence &&
                        !l.write && !l.finish && l.route->writer->terminal()==Writer::Terminal::Pending &&
                        Clock::now()<l.due && app_.bridge().cancel(in.key),"unsupported or stale outer lookup Cancel");
                l.cancel_sequence=l.lookup->receipt.sequence;
            } else if (in.frame.kind==FrameKind::Return) {
                if (!l.permitted) {
                    require(l.mark_sent && l.owner && mark(*l.owner)==in.frame.body,"overlap wrong admission ACK");
                    l.permitted=true;
                } else if (l.lookup_sent && l.lookup) {
                    const worker::MuxPacket packet{in.key,Direction::HostToWorker,0,FrameKind::Return,in.frame.body};
                    if (l.cancel_sequence) {
                        const auto& r=l.lookup->receipt;
                        const wire::Identity id{lookup_call,r.request.slot,r.request.domain,r.request.generation,
                                                r.owner.task,r.owner.scope,r.sequence};
                        const auto reply=wire::decode_reply(packet,in.key,id);
                        require(reply && std::get_if<wire::Error>(&reply->result) &&
                                std::get<wire::Error>(reply->result)==wire::Error::Cancelled &&
                                app_.bridge().receive(packet)==VM::Return::Retired && !app_.bridge().outstanding(in.key),
                                "outer lookup Cancel did not retire exactly its cancelled Return");
                        l.cancelled_return=true;
                    } else require(app_.bridge().receive(packet)==VM::Return::Delivered,"overlap lookup Return not owned");
                    l.lookup.reset();
                } else {
                    const auto ack=stream_wire::decode(in.frame.body,true);
                    require(l.write && l.write->sent && ack && *ack==l.write->message &&
                            l.route->writer->complete(ack->receipt,ack->success),"overlap writer Return not exact");
                    l.finish=l.write->offer.receipt.kind==Writer::Kind::Finish;
                    l.write.reset();
                }
            } else throw std::runtime_error("overlap fixture unsupported input frame");
        }
        void step(const nvm::Event& e) {
            require(!e.timer && e.kind!=nvm::Event::Kind::Trapped && e.kind!=nvm::Event::Kind::Completed,
                    "overlap fixture stopped or used a timer before exact completion");
            if (e.kind==nvm::Event::Kind::Cancel) {
                auto& a=lanes_[0];
                require(a.cancel_sequence==e.sequence && !a.vm_cancelled && app_.consume_cancel(),
                        "canonical VM Cancel targeted wrong or retired lookup scope");
                a.vm_cancelled=true;
            } else if (app_.is(e,Op::Permit)) require(app_.permit(),"overlap guest Permit refused");
            else if (app_.is(e,Op::Lookup)) {
                const auto offer=app_.stage_lookup();
                auto& a=lanes_[0];
                require(offer && a.route && offer->receipt.request==a.route->key && !a.lookup && !a.lookup_sent,
                        "lookup-free peer or duplicate lookup tried provider");
                a.lookup=*offer;
            } else if (e.kind==nvm::Event::Kind::HostRequest && !app_.is(e,Op::Receive)) {
                require(app_.offer_stream(),"overlap guest writer offer refused");
            }
        }
        bool output(Key key,Lane& l) {
            using namespace lookup_overlap_fixture;
            if (!l.owner || l.done) return false;
            if (!l.mark_sent) {
                l.mark_sent=channel_.send(key,FrameKind::Call,mark(*l.owner));
                if (l.mark_sent) l.call=marker_call;
                return l.mark_sent;
            }
            if (!l.permitted) return false;
            if (l.cancel_sequence) {
                if (!l.vm_cancelled || !l.cancelled_return) return false;
                if (!l.aborted) {
                    const auto terminal=app_.take_stream(l.route->key);
                    if (!terminal) return false;
                    require(*terminal==Writer::Terminal::AbortedBeforePublication,"cancelled A had already published writer output");
                    l.aborted=true;
                }
                // Terminal diagnostics, not a fabricated App Open or Finish.
                if (!l.report_head) return l.report_head=channel_.send(key,FrameKind::Head,worker::encode_head({503,{},0}));
                if (!l.report_end) return l.report_end=channel_.send(key,FrameKind::BodyEnd);
                return l.done=channel_.send(key,FrameKind::Done);
            }
            if (l.lookup && !l.lookup_sent) {
                require(app_.bridge().bind(key,lookup_call,*l.lookup) &&
                        app_.bridge().pump(key,channel_.sequence.at(key.slot),[&](const auto& p){return channel_.queue(p);})==Bridge::Send::Queued,
                        "overlap failed to queue canonical lookup");
                l.call=lookup_call;
                return l.lookup_sent=true;
            }
            if (l.lookup) return false;
            if (l.finish) {
                const auto retired=app_.take_stream(l.route->key);
                if (!retired) return false;
                require(*retired==Writer::Terminal::Complete,"overlap writer failed exact scoped close");
                require(channel_.send(key,FrameKind::Done),"overlap Done could not queue");
                return l.done=true;
            }
            if (!l.write) {
                const auto offer=l.route->writer->take();
                if (!offer) return false;
                require(offer->receipt.request==l.owner->request && offer->receipt.scope==l.owner->owner &&
                        l.route->writer->authorize(offer->receipt),"overlap writer lost receipt ownership");
                l.write.emplace(Lane::Write{*offer,{++l.call,offer->receipt,true}});
            }
            auto& write=*l.write;
            if (!write.framed) {
                const auto kind=write.offer.receipt.kind;
                if (kind==Writer::Kind::Open)
                    write.framed=channel_.send(key,FrameKind::Head,worker::encode_head({200,{},-1}));
                else if (kind==Writer::Kind::Chunk)
                    write.framed=channel_.send(key,FrameKind::BodyChunk,{
                        reinterpret_cast<const std::uint8_t*>(write.offer.bytes.data()),write.offer.bytes.size()});
                else write.framed=channel_.send(key,FrameKind::BodyEnd);
                return write.framed;
            }
            if (write.sent) return false;
            return write.sent=channel_.send(key,FrameKind::Call,stream_wire::encode(write.message));
        }
        lookup_overlap_fixture::Channel channel_;
        ReviewedScopedLookupApp app_;
        bool refused_live_drain_=false;
        std::array<Lane,2> lanes_{};
        std::size_t cursor_=0;
        worker::MuxClock::Anchors bank_{};
        std::uint64_t anchor_=0;
        nvm::ReactorWakeup wake_{1};
    };

    class PreparedChild final : public worker::PreparedScopedFixture {
    public:
        PreparedChild(int fd, std::shared_ptr<const nvr::Image> image, std::size_t count)
            : pipe_(fd,worker::PeerRole::Worker,Clock::now()+std::chrono::seconds(4)),
              vm_(ScopedLookupProfileV4::verify(std::move(image))), bridge_(vm_) {
            require(count == worker::MuxClock::anchor_count,"invalid lookup fixture anchor count");
        }
        int wake_descriptor() const override { return wake_.watch().descriptor(); }
        void check_ready(Clock::time_point until) override {
            advance(vm_,2048,[&](const auto&) {
                require(Clock::now()<until,"lookup fixture expired during verified VM startup");
                return std::ranges::all_of(vm_.receives_,[](const auto& e) { return e.has_value(); });
            });
        }
        bool run(Clock::time_point watchdog) override {
            using namespace lookup_prepared_fixture;
            pipe_.bound = std::min(watchdog,Clock::now()+4s);
            std::uint64_t seed{};
            require(::getrandom(&seed,sizeof(seed),GRND_NONBLOCK)==sizeof(seed),"lookup fixture anchor entropy failed");
            worker::MuxClock::Anchors bank;
            seed = (seed & 0x00ff'ffff'ffff'ffffULL) + 1;
            for (auto& token : bank) token = seed++;
            const auto anchor = worker::MuxClock::now();
            require(anchor.has_value(),"lookup fixture missing monotonic anchor");
            send_anchors(pipe_,bank);

            std::size_t served=0;
            while (const auto envelope=pipe_.next_assignment()) {
                serve_one(*envelope,*anchor,bank);
                ++served;
            }
            return served>0 && served<=lookup_prepared_fixture::route_limit;
        }
    private:
        using Bridge = ScopedLookupChildBridge;
        void serve_one(const lookup_prepared_fixture::Pipe::Incoming& envelope,std::uint64_t anchor,
                       worker::MuxClock::Anchors& bank) {
            using namespace lookup_prepared_fixture;
            const auto route = envelope.key;
            const auto request = worker::decode_assign(envelope.frame.body);
            const auto before = Clock::now();
            const auto sample = worker::MuxClock::now();
            require(request && request->kind==nvm::ServerRequest::request && request->method=="POST" &&
                    request->target=="/?lookup" && request->body_length==1 && envelope.deadline && sample,
                    "lookup fixture rejected Assign");
            const auto due = worker::MuxClock::anchored_due(anchor,*sample,bank,*envelope.deadline);
            require(due && *due>*sample && *due-*sample <= 2'000'000'000ULL,"lookup fixture original deadline invalid");
            const auto deadline = before+std::chrono::nanoseconds(*due-*sample);
            const auto data = pipe_.read(FrameKind::BodyChunk);
            const auto end = pipe_.read(FrameKind::BodyEnd);
            require(data.frame.body.size()==1 && data.frame.body[0]>='c' && data.frame.body[0]<='e' && end.frame.body.empty(),
                    "lookup fixture invalid staged body");
            const auto route_key = vm_.enqueue(request->target,deadline,std::string(1,static_cast<char>(data.frame.body[0])));
            require(route_key.has_value(),"lookup fixture could not queue real VM route");
            if (!vm_.assign_next()) {
                advance(vm_,2048,[&](const auto& event) {
                    require(event.kind!=nvm::Event::Kind::Cancel &&
                            (event.kind!=nvm::Event::Kind::HostRequest || vm_.is(event,Op::Receive)),
                            "lookup fixture saw unrelated host effect before successor Receive");
                    return vm_.is(event,Op::Receive) && vm_.assign_next();
                });
            }
            const auto assigned = vm_.last_assignment(*route_key);
            require(assigned.has_value(),"lookup fixture lost exact assignment receipt");
            const auto marker = mark(*assigned);
            pipe_.send(FrameKind::Call,marker);
            require(pipe_.read(FrameKind::Return).frame.body==marker,"lookup marker lacked exact owner ACK");

            std::optional<VM::Offer> offered;
            advance(vm_,2048,[&](const auto& event) {
                if (vm_.is(event,Op::Permit)) require(vm_.permit(),"lookup prepared worker lost permitted receipt");
                else if (vm_.is(event,Op::Lookup)) {
                    offered = vm_.stage_lookup();
                    require(offered && offered->receipt.request==*route_key &&
                            offered->receipt.owner==assigned->owner && offered->receipt.sequence>assigned->sequence,
                            "lookup receipt mismatched admitted identity");
                    return true;
                }
                return false;
            });
            require(bridge_.bind(route,lookup_call,*offered) &&
                    bridge_.pump(route,pipe_.sequence,[&](const auto& packet) { return pipe_.try_queue(packet); })==Bridge::Send::Queued,
                    "lookup fixture could not queue Call");
            pipe_.flush();
            auto answer = pipe_.read(FrameKind::Return,FrameKind::Cancel);
            bool cancelled = answer.frame.kind==FrameKind::Cancel;
            if (cancelled) {
                require(bridge_.cancel(route),"lookup fixture Cancel lacked exact outgoing route");
                advance(vm_,2048,[&](const auto& e) {
                    if (e.kind!=nvm::Event::Kind::Cancel) return false;
                    require(e.sequence==offered->receipt.sequence && vm_.consume_cancel(),"lookup fixture Cancel named wrong VM wait");
                    return true;
                });
                answer=pipe_.read(FrameKind::Return);
            }
            const auto status=bridge_.receive({route,worker::Direction::HostToWorker,0,FrameKind::Return,answer.frame.body});
            require(status==(cancelled ? VM::Return::Retired : VM::Return::Delivered) &&
                    !bridge_.outstanding(route),"prepared lookup Return failed exact settlement");
            if (cancelled) {
                closed(vm_,offered->receipt.request);
                pipe_.send(FrameKind::Head,worker::encode_head({503,{},0}));
            } else {
                send_diagnostic_output(*offered);
            }
            pipe_.send(FrameKind::BodyEnd);
            pipe_.send(FrameKind::Done);
            require(pipe_.retire(),"lookup fixture route not physically retired");
        }
        void send_diagnostic_output(const VM::Offer& offer) {
            using namespace lookup_prepared_fixture;
            std::string body;
            bool opened = false;
            advance(vm_,2048,[&](const auto& e) {
                if (!vm_.is(e,Op::Open) && !vm_.is(e,Op::Chunk) && !vm_.is(e,Op::Close)) return false;
                const auto& values = e.request.arguments;
                require(!values.empty() &&
                        vm_.vm_.scoped_host_request_scope(e.task,e.request.sequence)==offer.receipt.owner.scope &&
                        e.task==offer.receipt.owner.task,"fixture output escaped request scope");
                if (vm_.is(e,Op::Open)) {
                    require(!opened && values.size()==2 && values[1].bits==200,"invalid fixture Open");
                    opened=true;
                } else if (vm_.is(e,Op::Chunk)) {
                    require(opened && values.size()==2 && values[1].bytes.size()<=256-body.size(),"invalid fixture Chunk");
                    body+=values[1].bytes;
                } else {
                    require(opened && values.size()==1,"invalid fixture Close");
                    vm_.vm_.deliver(e.request.sequence,nvm::HostCompletion::ok());
                    return true;
                }
                vm_.vm_.deliver(e.request.sequence,nvm::HostCompletion::ok());
                return false;
            });
            advance(vm_,2048,[&](const auto&) {
                const auto finished = vm_.take(offer.receipt.request);
                if (!finished) return false;
                require(finished->result==VM::R::Result::Unanswered,"diagnostic fixture impersonated an HTTP writer");
                return true; // Observe bounded output only after its structured scope ends.
            });
            pipe_.send(FrameKind::Head,worker::encode_head({200,{},static_cast<std::int64_t>(body.size())}));
            pipe_.send(FrameKind::BodyChunk,{reinterpret_cast<const std::uint8_t*>(body.data()),body.size()});
        }
        lookup_prepared_fixture::Pipe pipe_;
        VM vm_;
        Bridge bridge_;
        nvm::ReactorWakeup wake_{1};
    };

public:
    static int prepared_child(int argc,char** argv) {
        return worker::run_prepared_lookup_transport_fixture(argc,argv,[](
            int fd,std::shared_ptr<const nvr::Image> image,std::size_t count)
                ->std::unique_ptr<worker::PreparedScopedFixture> {
            return std::make_unique<PreparedChild>(fd,std::move(image),count);
        });
    }


    static int overlap_child(int argc,char** argv) {
        return worker::run_prepared_lookup_overlap_fixture(argc,argv,[](
           int fd,std::shared_ptr<const nvr::Image> image,std::size_t capacity)
              ->std::unique_ptr<worker::PreparedScopedFixture> {
            return std::make_unique<OverlapChild>(fd,std::move(image),capacity);
        });
    }


#ifdef NEURA_PRIVATE_LOOKUP_BRIDGE
    // Two private Unix sequenced-packet endpoints stand in for responder-owned physical
    // transports in this narrow test. No TCP, HTTP parsing or HTTP credit.
    class PhysicalWriter {
    public:
        using Exchange = ScopedHttpOwnerExchange;
        using Lease = Exchange::Lease;
        explicit PhysicalWriter(Clock::time_point due, bool hold=false) : responder_(identity_.get_future()) {
            require(::socketpair(AF_UNIX, SOCK_SEQPACKET|SOCK_CLOEXEC|SOCK_NONBLOCK, 0, fds_.data())==0,
                    "fixture no private physical writer socketpair");
            try {
                thread_ = std::jthread([this,due,hold](std::stop_token stop) {
                    try {
                        identity_.set_value(Exchange::current_responder());
                        std::shared_ptr<const Binding> binding;
                        while (!stop.stop_requested() && Clock::now()<due) {
                            if ((binding=binding_.load())) break;
                            std::this_thread::sleep_for(std::chrono::milliseconds(1));
                        }
                        if (!binding) return;
                        auto writer=binding->exchange->bind_responder(binding->route);
                        if (!writer) { failed_ = true; return; }
                        while (!stop.stop_requested() && Clock::now()<due) {
                            bool final=false;
                            const auto settled=writer->write_next([&](const Lease::Offer& offer) {
                                const auto kind=offer.receipt.kind;
                                final=kind==Lease::Kind::Finish;
                                authorized_=true;
                                if (hold) {
                                    while (!stop.stop_requested() && !released_ && Clock::now()<due)
                                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                                    return false;
                                }
                                std::array<char,1+Lease::chunk_limit> packet{};
                                packet[0]=static_cast<char>(kind);
                                offer.bytes.copy(packet.data()+1,offer.bytes.size());
                                const auto size=offer.bytes.size()+1;
                                const auto written=::send(fds_[1],packet.data(),size,MSG_DONTWAIT|MSG_NOSIGNAL);
                                if (written!=static_cast<ssize_t>(size)) { failed_=true; return false; }
                                return true;
                            });
                            if (!settled) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); continue; }
                            if (hold || final) return;
                        }
                    } catch (...) { failed_=true; }
                });
            } catch (...) {
                for (const int fd:fds_) ::close(fd);
                throw;
            }
        }
        ~PhysicalWriter() {
            thread_.request_stop();
            thread_.join();
            for (const int fd:fds_) ::close(fd);
        }
        PhysicalWriter(const PhysicalWriter&)=delete;
        PhysicalWriter& operator=(const PhysicalWriter&)=delete;
        Exchange::Responder responder(Clock::time_point due) {
            require(responder_.wait_until(due)==std::future_status::ready,"responder identity did not start");
            return responder_.get();
        }
        void dispatch(std::shared_ptr<Exchange> exchange, Exchange::Route route) {
            require(!binding_.exchange(std::make_shared<const Binding>(Binding{std::move(exchange),route})),
                    "fixture tried to rebind the same physical request owner");
        }
        std::string confirm(Lease::Kind kind, std::string_view body) const {
            std::array<char,2+Lease::chunk_limit> packet{};
            const auto got=::recv(fds_[0],packet.data(),packet.size(),MSG_DONTWAIT);
            require(!failed_ && got>0 && packet[0]==static_cast<char>(kind) &&
                    std::string_view(packet.data()+1,static_cast<std::size_t>(got)-1)==body,
                    "typed ACK did not follow an exact physical write on its distinct responder transport");
            return std::string(packet.data()+1,static_cast<std::size_t>(got)-1);
        }
        std::string take_exact_output() const {
            std::string result;
            for (std::size_t i=0;i<=Lease::chunks_limit+1;++i) {
                std::array<char,2+Lease::chunk_limit> packet{};
                const auto count=::recv(fds_[0],packet.data(),packet.size(),MSG_DONTWAIT);
                require(!failed_ && count>0 && count<=static_cast<ssize_t>(1+Lease::chunk_limit),
                        "reviewed relay missing physical writer frame");
                const auto kind=static_cast<Lease::Kind>(packet[0]);
                if (i==0) require(kind==Lease::Kind::Open && count==1,"physical writer never opened");
                else if (kind==Lease::Kind::Finish) {
                    require(count==1,"physical writer Finish carried payload");
                    return result;
                } else {
                    require(kind==Lease::Kind::Chunk && count>1 &&
                            static_cast<std::size_t>(count-1)<=Lease::bytes_limit-result.size(),
                            "physical writer exceeded exact App chunk bounds");
                    result.append(packet.data()+1,static_cast<std::size_t>(count-1));
                }
            }
            throw std::runtime_error("reviewed relay physical writer had no Finish");
        }
        bool authorized() const { return authorized_; }
        void release() { released_=true; }
        bool healthy() const { return !failed_; }
    private:
        struct Binding { std::shared_ptr<Exchange> exchange; Exchange::Route route; };
        std::array<int,2> fds_{};
        std::promise<Exchange::Responder> identity_;
        std::future<Exchange::Responder> responder_;
        std::atomic<std::shared_ptr<const Binding>> binding_;
        std::atomic<bool> authorized_{false}, released_{false}, failed_{false};
        std::jthread thread_;
    };

    static void owner_exchange_revocation() {
        using Exchange=ScopedHttpOwnerExchange;
        using L=Exchange::Lease;
        const Exchange::Route route{42,{0,1},{3,5,0},{7,9}};
        const auto until=Clock::now()+std::chrono::seconds(1);
        PhysicalWriter owner(until,true);
        const auto owner_id=owner.responder(until);
        const auto exchange=Exchange::make(route,owner_id,until,1,0);
        require(exchange && !exchange->bind_responder(route),"reactor was allowed to claim responder writer");
        require(!Exchange::make(route,owner_id,Clock::now(),1,9),"expired exchange was admitted");
        const L::Receipt receipt{route.request,route.origin,1,L::Kind::Open};
        auto stale=route;
        ++stale.outer.generation;
        const Exchange::Message open{3,receipt,true};
        auto wrong=open;
        ++wrong.receipt.scope.scope;
        auto reuses_receive=open;
        reuses_receive.receipt.sequence=0;
        require(!exchange->offer(route,reuses_receive,{}) &&
                !exchange->offer(stale,open,{}) && !exchange->offer(route,wrong,{}) &&
                !exchange->offer(route,open,"bytes") && exchange->offer(route,open,{}) &&
                !exchange->offer(route,open,{}),"offer affinity, shape, or single-owner bound failed");
        // A different live thread cannot take the route, even before the real
        // responder binds, and using the exact authenticated identity.
        std::atomic<bool> stolen{false};
        std::jthread wrong_thread([&] { stolen=exchange->bind_responder(route).has_value(); });
        wrong_thread.join();
        require(!stolen,"first arrival stole the originating responder authority");
        owner.dispatch(exchange,route);
        while (!owner.authorized() && Clock::now()<until) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        unsigned called=0;
        auto queue=[&](const Exchange::Message&) { ++called; return true; };
        require(owner.authorized() && exchange->owns_physical(route,receipt) &&
                !exchange->owns_physical(stale,receipt) && !exchange->cancel(stale) &&
                exchange->flush(route,queue)==Exchange::Flush::Idle && exchange->cancel(route) &&
                exchange->owns_physical(route,receipt),"logical cancel did not preserve exact authorized writer debt");
        owner.release();
        while (exchange->owns_physical(route,receipt) && Clock::now()<until) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        require(owner.healthy() && !exchange->owns_physical(route,receipt) && called==0 &&
                exchange->flush(route,queue)==Exchange::Flush::Idle && called==0 &&
                !exchange->offer(route,open,{}),"revoked physical completion emitted an ACK or reused dead owner");

        const auto fresh_due=Clock::now()+std::chrono::seconds(1);
        ++stale.request.generation;
        PhysicalWriter successor(fresh_due);
        const auto fresh=Exchange::make(stale,successor.responder(fresh_due),fresh_due,1,9);
        require(fresh && !fresh->offer(stale,open,{}),"old VM generation reused a fresh route");
        const Exchange::Message new_open{3,{stale.request,stale.origin,10,L::Kind::Open},true};
        require(fresh->offer(stale,new_open,{}) && !fresh->offer(route,new_open,{}),"successor exact scope refused");
        successor.dispatch(fresh,stale);
        auto queue_exact=[&](const Exchange::Message& message) {
            require(message==new_open,"successor wrong typed acknowledgment");
            ++called;
            return called>1; // Exact intentional relay-queue backpressure, not physical socket backpressure.
        };
        while (!called && Clock::now()<fresh_due) {
            (void)fresh->flush(stale,queue_exact);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        require(called==1 && !fresh->offer(stale,new_open,{}) &&
                fresh->flush(route,queue_exact)==Exchange::Flush::Idle && called==1 &&
                fresh->flush(stale,queue_exact)==Exchange::Flush::Queued && called==2 &&
                fresh->flush(stale,queue_exact)==Exchange::Flush::Idle && called==2 &&
                successor.confirm(L::Kind::Open,{}).empty(),"fresh writer ACK was duplicated, lost, or confirmed before actual write");
    }
#endif



    static std::tuple<std::optional<worker::MuxKey>,bool,bool> permit_http_probe(ReviewedLookupHttp& http) {
        const auto& lane=http.relay_.lanes_[1];
        const bool committed=lane.marker_echo && http.held_grant_flush_==lane.key &&
            http.relay_.socket_.writing();
        return {lane.key,lane.permit_marker.has_value() && !lane.marker_echo,committed};
    }

    static void reviewed_host_relay(const char* path,bool http_service=false,bool assigned_loss=false,
                                    bool ingress_abort=false,bool controlled=false,bool capacity=false,
                                    bool supervised_debt=false,bool renewable=false,bool stale_credit=false,
                                    bool wall=false,bool host_governance=false) {
        using namespace lookup_prepared_fixture;
        using Relay=PreparedReviewedLookupRelay;
        using Exchange=Relay::Exchange;
        using Key=worker::MuxKey;
        const auto hash=util::sha256_file(path);
        require(hash.has_value(),"reviewed relay cannot pin SDK App");
        worker::ImageDigest digest{};
        const auto digit=[](char c){return c>='a'?c-'a'+10:c-'0';};
        for (std::size_t i=0;i<digest.size();++i)
            digest[i]=static_cast<std::uint8_t>((digit(hash->hex[2*i])<<4)|digit(hash->hex[2*i+1]));
        auto image=worker::PreparedMuxImage::pin(path,digest);
        sqlite3* db=nullptr;
        const auto opened=sqlite3_open(":memory:",&db);
        std::unique_ptr<sqlite3,decltype(&sqlite3_close)> close(db,sqlite3_close);
        require(opened==SQLITE_OK && sqlite3_exec(db,"CREATE TABLE catalog(key INTEGER PRIMARY KEY,value INTEGER);"
                "INSERT INTO catalog VALUES(7,-42)",nullptr,nullptr,nullptr)==SQLITE_OK,"real reviewed relay catalog");
        sqlite3_int64 size=0;
        std::unique_ptr<unsigned char,decltype(&sqlite3_free)> bytes(sqlite3_serialize(db,"main",&size,0),sqlite3_free);
        require(bytes && size>0 && size<=static_cast<sqlite3_int64>(private_lookup::catalog_limit),
                "reviewed relay catalog outside pin bound");
        std::string catalog(reinterpret_cast<const char*>(bytes.get()),static_cast<std::size_t>(size));
        close.reset();
        const auto pin=util::sha256_hex(catalog);
        if (wall) {
            using Probe=private_lookup::OwnerProbe;
            using namespace std::chrono_literals;
            auto service=Probe::held_http(image,catalog,pin,reviewed_lookup_wire::Mode::EscrowWallLease);
            struct Unblock { ~Unblock() { Probe::release(); } } unblock;
            const auto original=service.relay_.cap_;
            const auto started=service.relay_.started_;
            const auto hard=service.relay_.hard_cap_;
            const auto pid=service.pid();
            if (assigned_loss || stale_credit) {
                std::this_thread::sleep_until(started+1800ms);
                const auto cutoff=Clock::now()+250ms;
                if (assigned_loss) {
                    service.relay_.hold_wall_ack_for_test_=true;
                    require(!service.renew_idle_wall(2500ms,cutoff) && service.relay_.held_valid_wall_ack_for_test_ &&
                            service.relay_.control_generation_==2 && service.relay_.cap_==original,
                            "late wall Ack reopened expired or uncommitted host authority");
                } else {
                    service.relay_.remember_wall_ack_for_test_=true;
                    require(service.renew_idle_wall(2500ms,cutoff) && service.relay_.remembered_wall_ack_for_test_,
                            "could not obtain first real wall/anchor Ack");
                    const auto first_cap=service.relay_.cap_;
                    const auto first_bank=service.relay_.bank_;
                    service.relay_.stale_wall_ack_for_test_=service.relay_.remembered_wall_ack_for_test_;
                    std::this_thread::sleep_until(started+2500ms);
                    require(!service.renew_idle_wall(2500ms,Clock::now()+250ms) &&
                            service.relay_.control_generation_==4 && service.relay_.cap_==first_cap &&
                            service.relay_.bank_==first_bank,
                            "prior authenticated wall Ack replaced the live deadline or bank");
                }
                require(service.snapshot().failed && service.pid()<0 &&
                        ::waitpid(pid,nullptr,WNOHANG)==-1 && errno==ECHILD,
                        "ambiguous wall lease failed to reap exact child");
            } else {
                reviewed_lookup_http_test::retained_wall_lease(service,Probe::read,Probe::release,Probe::reads,
                    started,original,hard,[&] {
                        return std::pair{service.relay_.cap_,service.relay_.bank_};
                    },[&] {
                        // An obtained but unassigned exact local reservation
                        // prevents bank transfer; it must not later route.
                        const auto due=Clock::now()+200ms;
                        PhysicalWriter unused(due);
                        const auto responder=unused.responder(due);
                        nvm::ServerRequest request;
                        request.kind=nvm::ServerRequest::request; request.method="POST"; request.scheme="http";
                        request.target="/?peer"; request.body_length=-1;
                        request.headers={{"content-length","1"}};
                        const auto old=service.relay_.reserve(std::move(request),"z",responder,due);
                        require(old && !service.renew_idle_wall(2500ms,Clock::now()+200ms) &&
                                service.relay_.abandon_reservation(*old) && service.relay_.take_before_assign(*old),
                                "pending old-bank local reservation did not block renewal");
                        return [&,old] {
                            require(!service.relay_.assigned_key(*old) && !service.relay_.abandon_reservation(*old) &&
                                    !service.relay_.take_before_assign(*old),
                                    "historical reservation became valid under new bank");
                        };
                    });
            }
            std::cout << "bounded V4 wall renewal: "
                      << (stale_credit?"stale Ack reaped":assigned_loss?"late Ack reaped":"same heap beyond original deadline") << '\n';
            return;
        }
        if (renewable) {
            using Probe=private_lookup::OwnerProbe;
            auto service=Probe::held_http(image,catalog,pin,reviewed_lookup_wire::Mode::EscrowRenewal);
            struct Unblock { ~Unblock() { Probe::release(); } } unblock;
            if (stale_credit) {
                const auto pid=service.pid();
                service.relay_.remember_credit_ack_for_test_=true;
                require(service.renew_idle_credit(8192,Clock::now()+std::chrono::milliseconds(300)).has_value() &&
                        service.relay_.remembered_credit_ack_for_test_,"could not obtain real prior Ack for stale control");
                service.relay_.stale_credit_ack_for_test_=service.relay_.remembered_credit_ack_for_test_;
                require(!service.renew_idle_credit(8192,Clock::now()+std::chrono::milliseconds(300)) &&
                        service.relay_.control_generation_==4 && service.snapshot().failed &&
                        service.pid()<0 && ::waitpid(pid,nullptr,WNOHANG)==-1 && errno==ECHILD,
                        "prior authenticated Ack authorized a different renewal");
            } else if (assigned_loss) {
                const auto pid=service.pid();
                service.relay_.hold_credit_ack_for_test_=true;
                require(!service.renew_idle_credit(8192,Clock::now()+std::chrono::milliseconds(300)) &&
                        service.relay_.control_generation_==2 && service.relay_.charged_floor_==0 &&
                        service.relay_.held_valid_ack_for_test_ &&
                        service.snapshot().failed && service.pid()<0 && ::waitpid(pid,nullptr,WNOHANG)==-1 && errno==ECHILD,
                        "late authenticated renewal Ack was retried or reopened the old worker");
            } else reviewed_lookup_http_test::retained_credit_renewal(service,Probe::read,Probe::release,Probe::reads);
            std::cout << "authenticated finite V4 VM-credit renewal: "
                      << (stale_credit?"prior Ack rejected and exact child reaped":
                          assigned_loss?"late Ack discarded and exact child reaped":"same heap, monotone credit and real SQLite") << '\n';
            return;
        }
        if (supervised_debt) {
            using Probe=private_lookup::OwnerProbe;
            if (host_governance) {
                // Fail after authenticated child launch but before Owner
                // provisioning; the construction unwinder must close/reap
                // and repay both reserved obligation types.
                auto invalid=Probe::supervised(worker::PreparedMuxImage::pin(path,digest),catalog,
                    std::string(64,'0'),{1,ReviewedLookupSupervisor::Role::BoundedWall});
                const auto before=reviewed_lookup_http_test::parent_obligations();
                require(reviewed_lookup_http_test::no_owned_children(),
                        "host governance fixture must start without owned children");
                bool refused=false;
                try { (void)invalid.start(Clock::now()+std::chrono::seconds(1)); }
                catch (const std::invalid_argument&) { refused=true; }
                const auto after=reviewed_lookup_http_test::parent_obligations();
                const auto empty=invalid.snapshot();
                require(refused && before==after && reviewed_lookup_http_test::no_owned_children() &&
                        !empty.active && !empty.child_permits && !empty.executor_slots && !empty.wake_fd_slots,
                        "failed startup leaked a process, FD, executor or obligation");
            }
            auto supervisor=Probe::supervised(std::move(image),std::move(catalog),pin,
                host_governance ? ReviewedLookupSupervisor::Policy{1,ReviewedLookupSupervisor::Role::BoundedWall} :
                                  ReviewedLookupSupervisor::Policy{});
            struct Unblock { ~Unblock() { Probe::release(); } } unblock;
            reviewed_lookup_http_test::supervised_physical_debt(supervisor,Probe::read,Probe::release,Probe::reads,
                                                                Probe::exits,host_governance);
            std::cout << "supervised exact reap, retained native SQLite charge, real successor Busy then signed output\n";
            return;
        }
        if (capacity) {
            using Probe=private_lookup::OwnerProbe;
            auto service=Probe::held_http(image,catalog,pin,reviewed_lookup_wire::Mode::EscrowCapacity);
            struct Unblock { ~Unblock() { Probe::release(); } } unblock;
            reviewed_lookup_http_test::capacity_owner_refusal(service,Probe::read,Probe::release,Probe::reads,
                [](auto& http,bool paused){http.relay_.pause_capacity_ack_=paused;});
            std::cout << "authenticated V4 escrow capacity Call/Ack: exact no HTTP bytes, live pinned SQLite B then C and reap\n";
            return;
        }
        if (controlled) {
            using Probe=private_lookup::OwnerProbe;
            auto service=Probe::held_http(image,catalog,pin,reviewed_lookup_wire::Mode::ControlledPermit);
            struct Unblock { ~Unblock() { Probe::release(); } } unblock;
            reviewed_lookup_http_test::controlled_owner_abort(service,Probe::read,Probe::release,Probe::reads,
                [](auto& http,auto slot,bool after){Probe::hold_permit(http,slot,after);},
                [](auto& http){return ScopedLookupVmProbe::permit_http_probe(http);},assigned_loss);
            std::cout << "actual authenticated controlled Permit HTTP: "
                      << (assigned_loss?"queued Grant fallback":"one scoped Abort, independent B SQL and C reuse") << '\n';
            return;
        }
        if (ingress_abort) {
            using Probe=private_lookup::OwnerProbe;
            auto service=Probe::held_http(image,catalog,pin,reviewed_lookup_wire::Mode::PreReceiveAbort);
            struct Unblock { ~Unblock() { Probe::release(); } } unblock;
            reviewed_lookup_http_test::ingress_owner_abort(service,Probe::read,Probe::release,Probe::reads);
            std::cout << "negotiated pre-Receive abort: real reset, one final credit fence, same-child B and C, exact drain\n";
            return;
        }
        if (http_service) {
            std::uint64_t lost=0;
            if (assigned_loss) {
                using Probe=private_lookup::OwnerProbe;
                auto service=Probe::held_http(image,catalog,pin);
                struct Unblock { ~Unblock() { Probe::release(); } } unblock;
                lost=service.incarnation();
                reviewed_lookup_http_test::assigned_owner_loss(service,Probe::read,Probe::release,Probe::reads);
                std::cout << "assigned TCP reset: no synthetic HTTP; exact prior child reap; old SQLite debt settled physically\n";
            }
            // A deliberate new launch after both old owners and actual
            // provider retire; this is not automatic retry or state reuse.
            reviewed_lookup_http_test::composed(image,std::move(catalog),pin,lost);
            std::cout << "exact private V4 HTTP: two TCP owners, reset before Assign, same-connection successor, pinned SQLite and graceful reap\n";
            return;
        }
        Relay relay(image,std::move(catalog),pin,Clock::now()+2s);
        const auto original=Clock::now()+1500ms;
        const auto pid=relay.pid();
        struct Client {
            std::unique_ptr<PhysicalWriter> writer;
            std::optional<Relay::Reservation> reservation;
            std::optional<Key> key;
            std::string result;
            bool connected=false,complete=false;
        };
        std::array<Client,3> clients{};
        auto request_for=[](std::string target,std::size_t bytes) {
            nvm::ServerRequest request;
            request.kind=nvm::ServerRequest::request; request.method="POST"; request.scheme="http";
            request.target=std::move(target); request.body_length=-1;
            request.headers={{"content-length",std::to_string(bytes)}};
            return request;
        };
        auto admit=[&](unsigned index,std::string target,std::string body,Clock::time_point due) {
            auto& client=clients.at(index);
            client.writer=std::make_unique<PhysicalWriter>(due);
            auto request=request_for(std::move(target),body.size());
            const auto responder=client.writer->responder(due);
            if (index==0) {
                const Exchange::Route key{relay.incarnation(),{0,1},{1,1,0},{7,9}};
                require(!Exchange::make(key,responder,due,263,1) &&
                        Exchange::make_reviewed_v4(key,responder,due,263,1) &&
                        !Exchange::make_reviewed_v4(key,responder,due,264,1),
                        "reviewed V4 writer bound changed the established V3 writer cap");
            }
            client.reservation=relay.reserve(std::move(request),std::move(body),responder,due);
            require(client.reservation && !relay.assigned_key(*client.reservation),
                    "reviewed relay published a wire key before the original reservation was assigned");
        };
        admit(0,"/?lookup",std::string("a\0z",3),original);
        auto& sibling=clients[0];
        std::optional<Relay::Handoff> sibling_handoff;
        bool historical_queued_before_flush=false;
        while (Clock::now()<original && !sibling_handoff) {
            {
                Relay::OwnerTurn turn(relay);
                require(turn.read(),"reviewed relay could not read an actual live sibling");
                auto* lane=sibling.key ? relay.find(*sibling.key) : nullptr;
                if (lane && lane->marker && !lane->marker_echo) {
                    require(!historical_queued_before_flush && !relay.socket_.writing() && !relay.physical_debt(),
                            "historical marker was not observed before disposition");
                    const auto sequence=lane->sequence;
                    const auto key=*sibling.key;
                    bool rejected_reentry=false;
                    try { (void)relay.tick(); }
                    catch (const std::logic_error&) { rejected_reentry=true; }
                    require(rejected_reentry && lane->sequence==sequence && !lane->marker_echo &&
                            turn.commit() && lane->marker_echo && lane->sequence==sequence+1 &&
                            relay.socket_.writing() && !turn.commit() && !turn.read() &&
                            lane->sequence==sequence+1,"historical echo was not queued exactly once");
                    // There is only this one route. The exact historical
                    // marker Call has been consumed by read(), and this
                    // socket still owns its complete Return before send.
                    // The peer cannot yet authorize Lookup or writer output.
                    pollfd available{relay.socket_.descriptor(),POLLIN,0};
                    int ready;
                    do { ready=::poll(&available,1,0); } while (ready<0 && errno==EINTR && Clock::now()<original);
                    const auto snapshot=relay.routes_.snapshot(key);
                    require(ready==0 && !relay.physical_debt() && snapshot &&
                            snapshot->original_deadline==original,
                            "unflushed historical marker produced output, debt or a new deadline");
                    historical_queued_before_flush=true;
                } else require(turn.commit(),"reviewed relay could not commit a bounded sibling turn");
                require(turn.flush() && !turn.flush(),"reviewed relay could not flush exactly one sibling turn");
            }
            sibling.key=relay.assigned_key(*sibling.reservation);
            if (sibling.key) sibling_handoff=relay.take_handoff(*sibling.key);
            if (!sibling_handoff) require(relay.wait_for_activity(),"reviewed relay sibling wait failed");
        }
        require(historical_queued_before_flush && sibling_handoff && sibling.key && sibling.key->generation==1 &&
                sibling_handoff->route.outer==*sibling.key && !relay.abandon_reservation(*sibling.reservation),
                "a local reservation cancel reached the actual assigned App sibling");
        const auto original_snapshot=relay.admission_snapshot();
        require(original_snapshot.anchors_committed==1 && original_snapshot.assigned==1 &&
                !original_snapshot.reserved,"active sibling had inexact wire/anchor ownership");

        {
            PhysicalWriter unused(original);
            const auto responder=unused.responder(original);
            const auto abandoned=relay.reserve(request_for("/?peer",2),"ab",responder,original);
            require(abandoned && abandoned->slot!=sibling.key->slot && !relay.assigned_key(*abandoned) &&
                    relay.abandon_reservation(*abandoned),"exact pre-Assign local abandonment failed");
            const auto gone=relay.take_before_assign(*abandoned);
            require(gone && gone->reservation==*abandoned && gone->terminal==Relay::BeforeAssign::Abandoned &&
                    !relay.take_before_assign(*abandoned),"pre-Assign abandonment was not terminal exactly once");
            const auto expiry=Clock::now()+25ms;
            const auto expires=relay.reserve(request_for("/?peer",2),"cd",responder,expiry);
            require(expires && expires->slot==abandoned->slot && expires->nonce!=abandoned->nonce &&
                    !relay.abandon_reservation(*abandoned),"stale reservation affected its replacement");
            auto wrong=*expires; ++wrong.incarnation;
            require(!relay.abandon_reservation(wrong) && !relay.assigned_key(wrong),
                    "wrong relay incarnation stole a live reservation");
            std::this_thread::sleep_until(expiry);
            require(relay.tick(),"pre-Assign expiry killed the already assigned sibling");
            const auto expired=relay.take_before_assign(*expires);
            const auto after=relay.admission_snapshot();
            require(expired && expired->reservation==*expires && expired->terminal==Relay::BeforeAssign::Expired &&
                    !relay.assigned_key(*expires) && !relay.take_before_assign(*expires) &&
                    after.assigned==1 && !after.reserved && after.anchors_committed==1 &&
                    relay.assigned_key(*sibling.reservation)==sibling.key && relay.pid()==pid,
                    "pre-Assign expiry spent an anchor or changed the active sibling identity");

            // The actual successor must still receive the slot's first
            // wire generation even though two local reservation IDs died.
            admit(1,"/?peer","de",original);
            require(clients[1].reservation->slot==expires->slot && !relay.abandon_reservation(*expires) &&
                    !relay.abandon_reservation(*abandoned),"retired local identity escaped into live B");
        }
        sibling.writer->dispatch(std::move(sibling_handoff->exchange),sibling_handoff->route);
        sibling.connected=true;
        bool successor=false;
        const auto end=Clock::now()+2400ms;
        while (Clock::now()<end && !clients[2].complete) {
            require(relay.tick(),"reviewed host relay rejected live authenticated turn");
            for (auto& client:clients) {
                if (!client.reservation || client.complete) continue;
                if (!client.key) {
                    client.key=relay.assigned_key(*client.reservation);
                    if (!client.key) continue;
                    require(client.key->generation==(&client==&clients[2]?2u:1u),
                            "unpublished reservation incorrectly consumed a wire generation");
                }
                if (!client.connected) {
                    if (auto handoff=relay.take_handoff(*client.key)) {
                        require(handoff->route.incarnation==relay.incarnation() &&
                                handoff->route.outer==*client.key && !relay.take_handoff(*client.key),
                                "reviewed relay handed off one request twice or to the wrong process");
                        client.writer->dispatch(std::move(handoff->exchange),handoff->route);
                        client.connected=true;
                    }
                }
                if (auto result=relay.take_receipt(*client.key)) {
                    require(result->terminal==Relay::Terminal::Complete && client.connected && result->key==client.key,
                            "reviewed host relay did not receive a complete actual responder");
                    client.result=client.writer->take_exact_output();
                    client.complete=true;
                    client.writer.reset();
                }
            }
            if (clients[0].complete && clients[1].complete && !successor) {
                const auto& a=clients[0].result;
                const auto& b=clients[1].result;
                require((a=="/?lookup:11:3:219:value:-42|done" && b=="/?peer:12:2:201:no-lookup|done") ||
                        (a=="/?lookup:12:3:219:value:-42|done" && b=="/?peer:11:2:201:no-lookup|done"),
                        "real distinct writers did not receive exact signed and lookup-free App output");
                require(!relay.physical_debt() && relay.pid()==pid,"reviewed relay leaked SQL debt or replaced child");
                admit(2,"/?peer",std::string(65,'f'),Clock::now()+750ms);
                successor=true;
            }
            require(relay.wait_for_activity(),"reviewed relay wait failed");
        }
        const auto settled=relay.admission_snapshot();
        require(settled.anchors_committed==3 && !settled.assigned && !settled.reserved,
                "local reservations consumed transport credits or survived completion");
        relay.begin_drain();
        require(successor && clients[2].complete && clients[2].result=="/?peer:13:65:204:no-lookup|done" &&
                relay.drained() && relay.reap_drained(Clock::now()+750ms) && relay.pid()<0,
                "reviewed relay successor or exact graceful reap failed");
        std::cout << "true host relay: historical marker queued once before flush; unchanged SQLite, two writers, successor and drain\n";
    }

    static void reviewed_prepared(const char* path,const char* denied_path) {
        using namespace lookup_prepared_fixture;
        namespace v4=reviewed_lookup_wire;
        using Process=worker::PreparedMuxProcess;
        using Child=PreparedReviewedLookupChild;
        using Exchange=ScopedHttpOwnerExchange;
        using Lease=Exchange::Lease;
        using Sql=private_lookup::Relay;
        using Gate=private_lookup::OwnerProbe;
        const auto pin=[](const char* file) {
            const auto hash=util::sha256_file(file);
            require(hash.has_value(),"reviewed prepared test could not hash compiled image");
            worker::ImageDigest digest{};
            const auto digit=[](char c){return c>='a'?c-'a'+10:c-'0';};
            for (std::size_t i=0;i<digest.size();++i)
                digest[i]=static_cast<std::uint8_t>((digit(hash->hex[2*i])<<4)|digit(hash->hex[2*i+1]));
            return worker::PreparedMuxImage::pin(file,digest);
        };
        bool denied=false;
        try { (void)Process::start_reviewed_lookup_worker(pin(denied_path),Clock::now()+2s); }
        catch (const std::runtime_error& e) {
            denied=std::string_view(e.what()).find("authenticate")!=std::string_view::npos;
        }
        require(denied,"reviewed V4 dedicated child advertised Ready for a different exact profile");

        const auto ready=Clock::now()+2s;
        auto process=Process::start_reviewed_lookup_worker(pin(path),ready);
        const auto pid=process.pid();
        const auto bank=process.receive_anchors(ready);
        worker::WorkerMuxSocket socket(process.release_socket(),worker::PeerRole::Host,
                                       Child::limits,Child::packet_bytes,Child::pump_bytes);
        v4::Routes routes;

        sqlite3* db=nullptr;
        const auto opened=sqlite3_open(":memory:",&db);
        std::unique_ptr<sqlite3,decltype(&sqlite3_close)> close(db,sqlite3_close);
        require(opened==SQLITE_OK && sqlite3_exec(db,"CREATE TABLE catalog(key INTEGER PRIMARY KEY,value INTEGER);"
                "INSERT INTO catalog VALUES(7,-42)",nullptr,nullptr,nullptr)==SQLITE_OK,"reviewed V4 parent catalog setup failed");
        sqlite3_int64 size=0;
        std::unique_ptr<unsigned char,decltype(&sqlite3_free)> bytes(sqlite3_serialize(db,"main",&size,0),sqlite3_free);
        require(bytes && size>0 && size<=static_cast<sqlite3_int64>(private_lookup::catalog_limit),
                "reviewed V4 parent catalog outside bounds");
        close.reset();
        auto provider=Gate::open({reinterpret_cast<const char*>(bytes.get()),static_cast<std::size_t>(size)},
                                 static_cast<std::uint64_t>(pid));
        struct Release { ~Release(){Gate::release();} } release;
        Sql broker(provider);
        struct Lane {
            MuxKey key{};
            std::string target,body,result,offered_chunk;
            Clock::time_point deadline{};
            std::uint64_t sequence=0;
            std::size_t sent=0;
            std::optional<v4::credit::Credit> credit;
            std::optional<v4::lookup::Identity> admitted;
            std::optional<Exchange::Route> owner;
            std::shared_ptr<Exchange> exchange;
            std::unique_ptr<PhysicalWriter> writer;
            std::optional<Lease::Kind> frame;
            bool assigned=false,echoed=false,body_end=false,marker_echo_pending=false,finished=false,done=false;
        };
        std::array<Lane,2> lanes;
        constexpr MuxKey a{0,1},b{1,1},fresh{0,2};
        auto intent=[&](MuxKey key,std::string target,std::string body) {
            auto& lane=lanes.at(key.slot);
            lane=Lane{};
            lane.key=key;
            lane.target=std::move(target);
            lane.body=std::move(body);
        };
        intent(a,"/?lookup",std::string("a\0z",3));
        intent(b,"/?peer","de");
        std::optional<v4::lookup::Identity> pending;
        std::optional<v4::lookup::Identity> first_a;
        bool released=false,result_returned=false,a_done=false,b_done=false,fresh_done=false;
        unsigned anchors=0;
        std::size_t cursor=0;
        const auto cutoff=Clock::now()+3s;

        auto send=[&](Lane& lane,FrameKind kind,std::span<const std::uint8_t> body={}) {
            const worker::MuxPacket packet{lane.key,Direction::HostToWorker,lane.sequence,kind,body};
            auto result=worker::MuxResult::Protocol;
            const auto accepted=routes.enqueue(packet,Clock::now(),[&](const auto& p) {
                result=socket.queue(p);
                return result==worker::MuxResult::Accepted;
            });
            require(accepted || result==worker::MuxResult::Backpressure,"reviewed V4 host typed send rejected");
            if (accepted) ++lane.sequence;
            return accepted;
        };
        auto output=[&](Lane& lane) {
            if (lane.done) return false;
            if (!lane.assigned) {
                if (lane.key==b && (!pending || !Gate::read() || !broker.physical_debt())) return false;
                const auto before=Clock::now();
                const auto at=worker::MuxClock::now();
                require(at && anchors<bank.size(),"reviewed V4 missed bounded anchor");
                const auto grant=worker::MuxClock::remaining(bank[anchors],*at+1750'000'000ULL);
                require(grant.has_value(),"reviewed V4 Assign has no original anchor");
                nvm::ServerRequest request;
                request.kind=nvm::ServerRequest::request; request.method="POST"; request.scheme="http";
                request.target=lane.target; request.body_length=-1;
                request.headers={{"content-length",std::to_string(lane.body.size())}};
                const auto encoded=worker::encode_assign(request);
                const auto queued=socket.queue({lane.key,Direction::HostToWorker,0,FrameKind::Assign,encoded,grant});
                if (queued==worker::MuxResult::Backpressure) return false;
                lane.deadline=before+1750ms;
                require(queued==worker::MuxResult::Accepted &&
                        routes.begin(lane.key,lane.deadline,lane.body.size(),Clock::now()),
                        "reviewed V4 Assign did not commit both authenticated and typed ownership");
                ++anchors; lane.sequence=1; lane.assigned=true;
                return true;
            }
            if (lane.credit) {
                if (!lane.echoed) return lane.echoed=send(lane,FrameKind::Return,v4::credit::encode_credit(*lane.credit));
                const std::array<std::uint8_t,1> data{static_cast<std::uint8_t>(lane.body.at(lane.sent))};
                if (!send(lane,FrameKind::BodyChunk,data)) return false;
                ++lane.sent; lane.credit.reset(); lane.echoed=false;
                return true;
            }
            if (!lane.body_end && lane.sent==lane.body.size())
                return lane.body_end=send(lane,FrameKind::BodyEnd);
            if (lane.marker_echo_pending) {
                if (!send(lane,FrameKind::Return,v4::encode_admission(*lane.admitted))) return false;
                lane.marker_echo_pending=false;
                return true;
            }
            if (lane.key==a && pending && released && !result_returned) {
                result_returned=broker.flush(a,[&](MuxKey key,std::span<const std::uint8_t> body) {
                    const auto result=v4::lookup::decode_reply(
                        {key,Direction::HostToWorker,0,FrameKind::Return,body},a,*pending);
                    require(result && result->result==v4::lookup::Result{std::int64_t{-42}},
                            "reviewed V4 signed Return did not come from actual host catalog");
                    return send(lane,FrameKind::Return,body)?Sql::Send::Queued:Sql::Send::Backpressure;
                })==Sql::Flush::Queued;
                return result_returned;
            }
            if (!lane.exchange || !lane.frame) return false;
            const auto flushed=lane.exchange->flush(*lane.owner,[&](const auto& ack) {
                require(ack.success && ack.receipt.kind==lane.frame,"reviewed V4 exact physical writer failed");
                return send(lane,FrameKind::Return,v4::stream::encode(ack));
            });
            if (flushed!=Exchange::Flush::Queued) return false;
            lane.result+=lane.writer->confirm(*lane.frame,lane.offered_chunk);
            if (*lane.frame==Lease::Kind::Finish) lane.finished=true;
            lane.offered_chunk.clear(); lane.frame.reset();
            return true;
        };
        auto input=[&](MuxKey key,const worker::Frame& frame) {
            auto& lane=lanes.at(key.slot);
            const worker::MuxPacket p{key,Direction::WorkerToHost,0,frame.kind,frame.body};
            const auto before=routes.snapshot(key);
            require(lane.key==key && before && routes.observe(p,Clock::now()),
                    "reviewed V4 child emitted unowned or malformed typed frame");
            const std::span<const std::uint8_t> payload(frame.body);
            if (frame.kind==FrameKind::Call) {
                if (const auto permit=v4::credit::decode_credit(payload)) {
                    require(!lane.credit && permit->offset==lane.sent,"reviewed V4 credit escaped its byte range");
                    lane.credit=permit;
                } else if (!lane.admitted) {
                    lane.admitted=v4::admission(payload);
                    require(lane.admitted && lane.admitted->call==lane.body.size()+1,"non-dynamic reviewed V4 App marker");
                    const auto& id=*lane.admitted;
                    if (key==a) first_a=id;
                    else require(first_a && first_a->domain==id.domain && first_a->task!=id.task && first_a->scope!=id.scope,
                                 "reviewed V4 App did not retain heap authority and distinct scopes");
                    lane.owner=Exchange::Route{static_cast<std::uint64_t>(pid),key,
                        {id.domain,id.generation,id.slot},{id.task,id.scope}};
                    lane.writer=std::make_unique<PhysicalWriter>(lane.deadline);
                    lane.exchange=Exchange::make(*lane.owner,lane.writer->responder(lane.deadline),lane.deadline,id.call,id.sequence);
                    require(static_cast<bool>(lane.exchange),"reviewed V4 could not attach exact responder");
                    lane.writer->dispatch(lane.exchange,*lane.owner);
                    lane.marker_echo_pending=true;
                } else if (payload.size()==v4::lookup::call_bytes) {
                    const auto& id=*lane.admitted;
                    const v4::lookup::Admission authority{key,before->last_call+1,id.slot,id.domain,id.generation,
                                                          id.task,id.scope,id.sequence};
                    const auto call=v4::lookup::decode_call(p,authority);
                    require(key==a && !pending && call && call->key==7 && call->id.call==id.call+1 &&
                            broker.accept(p,authority,provider.generation(),lane.deadline)==Sql::Intake::Staged,
                            "reviewed V4 physical lookup did not have exact admitted route");
                    pending=call->id;
                } else {
                    const auto message=v4::stream::decode_bounded(payload,v4::call_limit);
                    require(lane.frame && message && lane.exchange->offer(*lane.owner,*message,lane.offered_chunk),
                            "reviewed V4 typed App writer lost originating responder");
                }
            } else if (frame.kind==FrameKind::Head) {
                require(!lane.frame,"reviewed V4 response credit already held");
                lane.frame=Lease::Kind::Open;
            } else if (frame.kind==FrameKind::BodyChunk) {
                require(!lane.frame,"reviewed V4 chunk arrived before previous ACK");
                lane.frame=Lease::Kind::Chunk;
                lane.offered_chunk.assign(payload.begin(),payload.end());
            } else if (frame.kind==FrameKind::BodyEnd) {
                require(!lane.frame,"reviewed V4 finish arrived before previous ACK");
                lane.frame=Lease::Kind::Finish;
            } else if (frame.kind==FrameKind::Done) {
                require(lane.finished && routes.retire(key,[&](MuxKey exact){return socket.retire(exact);}),
                        "reviewed V4 route was not physically written or retained wire debt");
                lane.done=true;
                if (key==b) {
                    require(lane.result=="/?peer:11:2:201:no-lookup|done" && !a_done && pending &&
                            broker.physical_debt() && Gate::reads()==1 && process.pid()==pid,
                            "reviewed V4 unrelated physical peer did not finish during real SQLite debt");
                    Gate::release(); released=true; b_done=true;
                } else if (key==a) {
                    require(released && result_returned && lane.result=="/?lookup:12:3:219:value:-42|done",
                            "reviewed V4 lost signed actual lookup/NUL-body response");
                    a_done=true;
                    intent(fresh,"/?peer","f");
                } else {
                    require(key==fresh && lane.result=="/?peer:13:1:102:no-lookup|done",
                            "reviewed V4 successor failed retained real App state");
                    fresh_done=true;
                }
            } else throw std::runtime_error("reviewed V4 unexpected worker frame");
        };
        while (Clock::now()<cutoff && !fresh_done) {
            require(!bad(socket.read_once()),"reviewed V4 authenticated Unix read failed");
            if (const auto key=socket.received()) {
                const auto frame=socket.pop(*key);
                require(frame.has_value(),"reviewed V4 lost committed incoming frame");
                input(*key,*frame);
            }
            if (!socket.writing())
                for (std::size_t i=0;i<lanes.size();++i) {
                    const auto index=(cursor+i)%lanes.size();
                    if (output(lanes[index])) { cursor=(index+1)%lanes.size(); break; }
                }
            require(!bad(socket.write_once()),"reviewed V4 authenticated Unix write failed");
            if (!socket.writing()) wait(socket.descriptor(),POLLIN);
        }
        require(a_done && b_done && fresh_done && anchors==3 && Gate::reads()==1 && !broker.physical_debt() &&
                process.pid()==pid && ::shutdown(socket.descriptor(),SHUT_WR)==0 &&
                process.reap_until(Clock::now()+1s) && process.pid()<0,
                "reviewed V4 did not independently settle SQLite debt and reap actual drained child");
        std::cout << "distinct authenticated confined V4 worker: real credited bodies, physical writers, host-only SQLite overlap, successor and structured drain\n";
    }

    static void outer_overlap(const char* path,bool cancel_lookup=false,bool physical_owners=false,
                              bool http_owners=false,bool http_reset=false) {
        using namespace lookup_overlap_fixture;
        using worker::PreparedMuxProcess;
        using Host=private_lookup::Relay;
        using Gate=private_lookup::OwnerProbe;
        using Exchange=ScopedHttpOwnerExchange;
        require(!(physical_owners && (http_owners || cancel_lookup)) &&
                (http_reset == (http_owners && cancel_lookup)),"overlap fixture mode conflict");
        if (physical_owners) owner_exchange_revocation();
        const auto hash=util::sha256_file(path);
        require(hash.has_value(),"overlap fixture cannot hash compiled App");
        worker::ImageDigest digest{};
        auto digit=[](char c){return c>='a'?c-'a'+10:c-'0';};
        for (std::size_t n=0;n<digest.size();++n)
            digest[n]=static_cast<std::uint8_t>((digit(hash->hex[2*n])<<4)|digit(hash->hex[2*n+1]));
        const auto sealed=worker::PreparedMuxImage::pin(path,digest);
        const auto startup=Clock::now()+2s;
        auto process=PreparedMuxProcess::start_lookup_overlap_fixture(sealed,startup);
        const auto pid=process.pid();
        const auto bank=process.receive_anchors(startup);
        Channel remote(process.release_socket(),worker::PeerRole::Host);
        const auto cutoff=Clock::now()+3s;

        sqlite3* db=nullptr;
        const auto opened=sqlite3_open(":memory:",&db);
        std::unique_ptr<sqlite3,decltype(&sqlite3_close)> close(db,sqlite3_close);
        require(opened==SQLITE_OK && sqlite3_exec(db,"CREATE TABLE catalog(key INTEGER PRIMARY KEY,value INTEGER);"
                "INSERT INTO catalog VALUES(7,-42)",nullptr,nullptr,nullptr)==SQLITE_OK,"outer overlap catalog setup failed");
        sqlite3_int64 size=0;
        std::unique_ptr<unsigned char,decltype(&sqlite3_free)> bytes(sqlite3_serialize(db,"main",&size,0),sqlite3_free);
        require(bytes && size>0 && size<=static_cast<sqlite3_int64>(private_lookup::catalog_limit),"outer overlap catalog bounds");
        close.reset();
        auto provider=Gate::open({reinterpret_cast<const char*>(bytes.get()),static_cast<std::size_t>(size)},
                                 static_cast<std::uint64_t>(pid));
        struct Unhold { ~Unhold(){Gate::release();} } unhold;
        Host broker(provider);
        lookup_http_fixture::Gate http_gate;
        std::optional<http::ListenerSet> listener;
        if (http_owners) {
            const http::ListenEndpoint endpoint{"127.0.0.1",0,{}};
            http::ListenerLimits limits;
            limits.connections=2;
            limits.http.http2={false,false,1};
            limits.http.head_timeout=2500ms;
            limits.http.request_timeout=2300ms;
            limits.http.body_idle_timeout=500ms;
            limits.http.min_body_rate=0;
            limits.http.request={1024,1};
            limits.http.response_bytes=Exchange::Lease::bytes_limit;
            // Bind only after exact confined App startup and pinned host catalog validation.
            listener.emplace(std::span(&endpoint,1),limits);
        }
        struct Lane {
            Clock::time_point deadline{};
            std::optional<wire::Admission> admitted;
            std::optional<std::vector<std::uint8_t>> ack;
            std::optional<Lease::Kind> frame;
            std::optional<Exchange::Route> route;
            std::shared_ptr<Exchange> exchange;
            std::unique_ptr<PhysicalWriter> physical;
            std::unique_ptr<lookup_http_fixture::Owner> http_owner;
            std::optional<lookup_http_fixture::Owner::Staged> staged;
            std::string chunk, body;
            std::uint64_t writer_sequence=0;
            std::uint32_t calls=0;
            unsigned input=0;
            bool started=false, ended=false, finished=false, done=false, aborted_head=false;
        };
        std::array<Lane,2> lanes{};
        if (listener)
            for (std::uint32_t i=0;i<lanes.size();++i)
                lanes[i].http_owner=std::make_unique<lookup_http_fixture::Owner>(
                    *listener,http_gate,i,cutoff,http_reset && i==0);
        bool lookup=false, released=false;
        bool withheld_peer_chunk=false, revoked=false, cancel_sent=false, cancel_return_sent=false;
        bool http_reset_sent=false, http_reset_seen=false;
        std::optional<wire::Identity> a_receipt;
        auto b_ack_held=[&] {
            const auto& b=lanes[1];
            return withheld_peer_chunk && !b.done &&
                (http_reset ? b.frame==Lease::Kind::Chunk : b.ack.has_value());
        };
        std::size_t cursor=0;

        auto input=[&](const Pipe::Incoming& in) {
            auto& l=lanes.at(in.key.slot);
            const auto& payload=in.frame.body;
            if (in.frame.kind==FrameKind::Call) {
                require(!l.ack,"overlap multiple outbound Return owners");
                if (!l.admitted) {
                    l.admitted=admission(in);
                    if (in.key.slot==1) {
                        require(lanes[0].admitted && l.admitted->domain==lanes[0].admitted->domain &&
                                l.admitted->slot!=lanes[0].admitted->slot && l.admitted->task!=lanes[0].admitted->task &&
                                l.admitted->scope!=lanes[0].admitted->scope,"outer overlap lost independent App scope identity");
                    }
                    l.calls=marker_call;
                    l.writer_sequence=l.admitted->minimum_sequence;
                    l.ack=payload;
                    if (physical_owners || http_owners) {
                        const auto& owner=*l.admitted;
                        l.route=Exchange::Route{static_cast<std::uint64_t>(pid),in.key,
                            {owner.domain,owner.generation,owner.slot},{owner.task,owner.scope}};
                        if (l.http_owner) {
                            require(l.staged.has_value(),"App marker reached an unstaged HTTP owner");
                            l.exchange=Exchange::make(*l.route,l.staged->responder,l.deadline,marker_call,l.writer_sequence);
                            require(static_cast<bool>(l.exchange),"HTTP responder could not bind exact App admission");
                            l.http_owner->dispatch(l.exchange,*l.route);
                        } else {
                            l.physical=std::make_unique<PhysicalWriter>(l.deadline);
                            l.exchange=Exchange::make(*l.route,l.physical->responder(l.deadline),
                                                     l.deadline,marker_call,l.writer_sequence);
                            require(static_cast<bool>(l.exchange),"physical responder could not bind exact App admission");
                            l.physical->dispatch(l.exchange,*l.route);
                        }
                    }
                } else if (in.key.slot==0 && !lookup) {
                    const worker::MuxPacket p{in.key,Direction::WorkerToHost,0,FrameKind::Call,payload,in.deadline};
                    const auto parsed=wire::decode_call(p,*l.admitted);
                    require(parsed && parsed->key==7 && !l.frame &&
                            broker.accept(p,*l.admitted,provider.generation(),l.deadline)==Host::Intake::Staged,
                            "outer overlap invalid first lookup");
                    l.calls=lookup_call;
                    l.writer_sequence=parsed->id.sequence;
                    a_receipt=parsed->id;
                    lookup=true;
                } else {
                    const auto receipt=stream_wire::decode(payload,true);
                    const auto& owner=*l.admitted;
                    require(receipt && receipt->success && receipt->call==l.calls+1 && l.frame==receipt->receipt.kind &&
                            receipt->receipt.request==VM::R::Key{owner.domain,owner.generation,owner.slot} &&
                            receipt->receipt.scope==VM::R::Origin{owner.task,owner.scope} &&
                            receipt->receipt.sequence>l.writer_sequence,"outer overlap writer receipt attribution failed");
                    l.writer_sequence=receipt->receipt.sequence;
                    ++l.calls;
                    if (l.exchange) {
                        require(l.exchange->offer(*l.route,*receipt,l.chunk),
                                "authenticated App writer could not stage exact owner offer");
                        return; // No wire Return until this responder actually writes.
                    }
                    if (*l.frame==Lease::Kind::Chunk) {
                        l.body+=std::exchange(l.chunk,{});
                        if (cancel_lookup && in.key.slot==1 && !revoked) withheld_peer_chunk=true;
                    }
                    if (*l.frame==Lease::Kind::Finish) l.finished=true;
                    l.frame.reset();
                    l.ack=payload;
                }
            } else if (in.frame.kind==FrameKind::Done) {
                const bool aborted=cancel_lookup && in.key.slot==0;
                require((aborted ? (l.aborted_head && l.ended && !l.finished && !l.started && l.body.empty() &&
                                    cancel_sent && cancel_return_sent && b_ack_held() && broker.physical_debt() &&
                                    (!http_reset || (http_reset_seen && l.http_owner->writer_attempts()==0)))
                                 : l.finished) && !l.ack && !l.frame && remote.socket.retire(in.key),
                        "outer route bypassed exact writer Finish/cancel or packet retirement");
                l.done=true;
            } else {
                require(l.admitted && !l.frame && !l.ack && !l.ended,"outer overlap output had no incremental owner credit");
                if (cancel_lookup && in.key.slot==0) {
                    require(cancel_sent && cancel_return_sent && !l.started && !l.finished && l.body.empty(),
                            "cancelled A published App writer traffic");
                    if (in.frame.kind==FrameKind::Head) {
                        const auto diagnostic=worker::decode_head(payload);
                        require(!l.aborted_head && diagnostic && diagnostic->status==503 &&
                                diagnostic->body_length==0 && diagnostic->headers.empty(),
                                "cancelled A emitted non-diagnostic Head");
                        l.aborted_head=true;
                    } else if (in.frame.kind==FrameKind::BodyEnd) {
                        require(l.aborted_head && payload.empty(),"cancel diagnostic body was not empty");
                        l.ended=true;
                    } else throw std::runtime_error("cancelled A emitted streamed payload");
                } else if (in.frame.kind==FrameKind::Head) {
                    const auto header=worker::decode_head(payload);
                    require(!l.started && header && header->status==200 && header->body_length==-1,
                            "outer overlap writer did not open real 200 stream");
                    l.started=true;
                    l.frame=Lease::Kind::Open;
                } else if (in.frame.kind==FrameKind::BodyChunk) {
                    require(l.started && !payload.empty() && payload.size()<=Lease::chunk_limit &&
                            payload.size()<=Lease::bytes_limit-l.body.size(),"outer overlap writer chunk outside limits");
                    l.chunk.assign(payload.begin(),payload.end());
                    l.frame=Lease::Kind::Chunk;
                } else if (in.frame.kind==FrameKind::BodyEnd) {
                    require(l.started && payload.empty(),"outer overlap writer Finish missing status");
                    l.ended=true;
                    l.frame=Lease::Kind::Finish;
                } else throw std::runtime_error("outer overlap invalid writer frame");
            }
        };
        auto output=[&](std::uint32_t index) {
            auto& l=lanes[index];
            const MuxKey key{index,1};
            if (l.done) return false;
            if (l.exchange && l.frame) {
                const auto result=l.exchange->flush(*l.route,[&](const Exchange::Message& message) {
                    require(message.success && message.receipt.kind==l.frame && message.call==l.calls,
                            "physical host writer failed or credited wrong authenticated route");
                    if (http_reset && index==1 && message.receipt.kind==Lease::Kind::Chunk && !lanes[0].done) {
                        // This is already a real physical writer completion;
                        // retain its exact ACK, never re-run the write.
                        withheld_peer_chunk=true;
                        return false;
                    }
                    return remote.send(key,FrameKind::Return,stream_wire::encode(message));
                });
                if (result!=Exchange::Flush::Queued) return false;
                if (l.physical) l.body+=l.physical->confirm(*l.frame,l.chunk);
                else l.body+=l.chunk; // Client separately verifies actual wire bytes.
                if (*l.frame==Lease::Kind::Finish) l.finished=true;
                l.frame.reset();
                l.chunk.clear();
                return true;
            }
            if (l.ack) {
                if (cancel_lookup && index==1 && withheld_peer_chunk && !lanes[0].done) return false;
                if (!remote.send(key,FrameKind::Return,*l.ack)) return false;
                l.ack.reset();
                return true;
            }
            if (l.input==0) {
                if (index==1 && (!lookup || !Gate::read() || !broker.physical_debt())) return false;
                if (l.http_owner && !l.staged) {
                    l.staged=l.http_owner->take_ready();
                    if (!l.staged) return false;
                }
                nvm::ServerRequest request;
                request.method="POST"; request.target=index==0?"/?lookup":"/?peer"; request.body_length=1;
                // Start elapsed-time conversion before sampling the shared
                // worker clock; never extend the original HTTP deadline.
                const auto before=Clock::now();
                const auto now=worker::MuxClock::now();
                require(now.has_value(),"outer overlap original clock missing");
                l.deadline=Clock::now()+1700ms;
                std::uint64_t bound=1'700'000'000ULL;
                if (l.staged) {
                    l.deadline=std::min(before+1700ms,l.staged->deadline);
                    const auto left=std::chrono::duration_cast<std::chrono::nanoseconds>(l.deadline-Clock::now()).count();
                    require(left>0 && static_cast<std::uint64_t>(left)<=UINT64_MAX-*now,
                            "V4 HTTP original deadline expired before Assign");
                    bound=static_cast<std::uint64_t>(left);
                }
                const auto grant=worker::MuxClock::remaining(bank[index],*now+bound);
                require(grant && remote.send(key,FrameKind::Assign,worker::encode_assign(request),grant),
                        "outer overlap failed anchored ingress");
            } else if (l.input==1) {
                const auto one=l.staged?l.staged->body:static_cast<char>('c'+index);
                const std::array<std::uint8_t,1> bytes{static_cast<std::uint8_t>(one)};
                if (!remote.send(key,FrameKind::BodyChunk,bytes)) return false;
            } else if (l.input==2) {
                if (!remote.send(key,FrameKind::BodyEnd)) return false;
            } else if (cancel_lookup && index==0 && withheld_peer_chunk && !cancel_return_sent) {
                if (!revoked) {
                    if (http_reset) {
                        if (!http_reset_sent) {
                            if (!lanes[1].http_owner->try_prefix("/?peer:11:1:100:no-lookup")) return false;
                            const auto count=http_gate.snapshot();
                            require(count.transports==2 && count.requests==2 && a_receipt && b_ack_held() &&
                                    broker.physical_debt() && !l.started && l.http_owner->connected_and_quiet() &&
                                    l.http_owner->writer_attempts()==0,
                                    "V4 client reset was not before A output with a real B prefix and held lookup debt");
                            l.http_owner->reset_client();
                            http_reset_sent=true;
                            return true;
                        }
                        const auto lost=l.http_owner->take_reset();
                        if (!lost) return false;
                        const auto count=http_gate.snapshot();
                        require(l.route && *lost==*l.route && count.transports==1 && count.requests==1 &&
                                count.retiring_transports==0 && lanes[1].http_owner->healthy() &&
                                l.http_owner->writer_attempts()==0,
                                "V4 reset did not retire exactly A's original HTTP responder");
                        http_reset_seen=true;
                    }
                    require(a_receipt && broker.physical_debt() && Gate::reads()==1 && !l.started && b_ack_held() &&
                            broker.revoke(key,*a_receipt),"host did not revoke exact held A while B owned a Chunk");
                    revoked=true;
                }
                if (!cancel_sent) return cancel_sent=remote.send(key,FrameKind::Cancel);
                cancel_return_sent=broker.flush(key,[&](MuxKey credited,std::span<const std::uint8_t> body) {
                    const auto reply=wire::decode_reply({credited,Direction::HostToWorker,0,FrameKind::Return,body},key,*a_receipt);
                    require(reply && std::get_if<wire::Error>(&reply->result) &&
                            std::get<wire::Error>(reply->result)==wire::Error::Cancelled,"broker sent result for revoked A");
                    return remote.send(credited,FrameKind::Return,body)?Host::Send::Queued:Host::Send::Backpressure;
                })==Host::Flush::Queued;
                return cancel_return_sent;
            } else if (!cancel_lookup && index==0 && released && !l.started) {
                return broker.flush(key,[&](MuxKey credited,std::span<const std::uint8_t> body) {
                    return remote.send(credited,FrameKind::Return,body)?Host::Send::Queued:Host::Send::Backpressure;
                })==Host::Flush::Queued;
            } else return false;
            ++l.input;
            return true;
        };

        while (Clock::now()<cutoff && (!lanes[0].done || !lanes[1].done || (http_reset && !released))) {
            if (auto next=remote.read()) input(*next);
            require(!remote.eof,"overlap child closed before both real routes");
            if (lanes[1].done && !released) {
                require(lanes[1].body=="/?peer:11:1:100:no-lookup|done" && !lanes[0].started &&
                        broker.physical_debt() && Gate::reads()==1 && process.pid()==pid,
                        "peer had no useful independently finished output before held A Return");
                if (cancel_lookup)
                    require(lanes[0].done && lanes[0].aborted_head && lanes[0].ended &&
                            !lanes[0].finished && lanes[0].body.empty(),
                            "cancelled A was not independently retired before real B Finish");
                bool completed_peer=true;
                if (http_owners) {
                    const auto count=http_gate.snapshot();
                    const auto finished=lanes[1].http_owner->try_response("/?peer:11:1:100:no-lookup|done");
                    require(Clock::now()<lanes[1].deadline && count.retiring_transports==0 &&
                            lanes[0].http_owner->healthy() && lanes[1].http_owner->healthy() &&
                            broker.physical_debt() && !lanes[0].started,
                            "V4 HTTP lost a responder or physical debt before B could finish");
                    if (http_reset) {
                        require(http_reset_seen && count.transports==1 && count.requests<=1 && lanes[0].done &&
                                lanes[0].http_owner->writer_attempts()==0,
                                "cancelled A retained HTTP ownership or B transport was lost");
                    } else {
                        require(count.transports==2 && count.requests>=1 && !lanes[0].done &&
                                lanes[0].http_owner->connected_and_quiet(),
                                "V4 HTTP lost an originating transport or A scope before B could finish");
                    }
                    // Request RAII can retire just after the actual Finish/ACK.
                    // Leave both clients live while observing the count. Never
                    // block the Unix reactor waiting for the TCP test client.
                    completed_peer=finished && count.requests==(http_reset?0u:1u);
                    if (completed_peer)
                        require(lanes[1].http_owner->connected_and_quiet(),
                                "B TCP owner did not remain open after freeing its request lease");
                }
                if (completed_peer) {
                    Gate::release();
                    released=true;
                }
            }
            if (!remote.socket.writing()) {
                for (std::uint32_t n=0;n<lanes.size();++n) {
                    const auto lane=static_cast<std::uint32_t>((cursor+n)%lanes.size());
                    if (output(lane)) { cursor=(lane+1)%lanes.size(); break; }
                }
            }
            remote.write();
            if (!remote.socket.writing()) remote.idle();
        }
        if (cancel_lookup) {
            require(released && lanes[0].done && lanes[1].done && revoked && cancel_sent && cancel_return_sent &&
                    withheld_peer_chunk && !lanes[0].started && Gate::reads()==1 && process.pid()==pid &&
                    Gate::wait([&] { return !broker.physical_debt(); }),
                    "outer overlap cancellation did not finish both scopes and repay physical debt");
        } else {
            require(released && lanes[0].done && lanes[1].done && !broker.physical_debt() && Gate::reads()==1 &&
                    lanes[0].body=="/?lookup:12:1:99:value:-42|done" && process.pid()==pid,
                    "outer overlap lost same-App signed result or independent peer receipt");
        }
        if (http_owners) {
            if (http_reset)
                require(http_reset_sent && http_reset_seen && lanes[0].http_owner->writer_attempts()==0,
                        "V4 reset produced an A HTTP writer effect or no exact loss receipt");
            else lanes[0].http_owner->expect_response("/?lookup:12:1:99:value:-42|done",lanes[0].deadline);
            http_gate.begin_drain();
            listener.reset();
            for (auto& lane:lanes) {
                require(lane.http_owner->healthy(),"V4 HTTP responder failed before shutdown");
                lane.http_owner.reset();
            }
            const auto closed=http_gate.snapshot();
            require(closed.draining && closed.transports==0 && closed.requests==0 && closed.retiring_transports==0,
                    "V4 HTTP did not retire both real responder lifetimes");
        }
        require(::shutdown(remote.socket.descriptor(),SHUT_WR)==0 &&
                process.reap_until(Clock::now()+1s) && process.pid()<0,"outer overlap failed exact child reap");
        std::cout << (http_reset
            ? "real loopback HTTP/1 A reset: zero A writer effects; B finished; SQLite physical retire and structured drain\n"
            : http_owners
            ? "two real loopback HTTP/1 connections: B finished while A held SQLite debt, then A signed output and clean reap\n"
            : physical_owners
            ? "two authenticated V4 routes: distinct responder-owned Unix writes before exact ACK; no HTTP transport tested\n"
            : cancel_lookup
            ? "two live prepared V4 routes: cancelled A and exact B Finish with independent SQLite debt, then structured drain\n"
            : "two live prepared V4 outer routes: independent peer Finish preceded real held SQLite Return\n");
    }

    static void prepared_transport(const char* compiled, const char* old_v3, const char* wrong_signature) {
        using namespace lookup_prepared_fixture;
        using worker::PreparedMuxImage;
        using worker::PreparedMuxProcess;
        using Host = private_lookup::Relay;
        using Gate = private_lookup::OwnerProbe;
        const auto pin = [](const char* path) {
            const auto file = util::sha256_file(path);
            require(file.has_value(),"prepared lookup fixture could not hash compiled image");
            worker::ImageDigest digest{};
            auto digit=[](char c) { return c>='a' ? c-'a'+10 : c-'0'; };
            for (std::size_t i=0;i<digest.size();++i)
                digest[i]=static_cast<std::uint8_t>((digit(file->hex[2*i])<<4)|digit(file->hex[2*i+1]));
            return PreparedMuxImage::pin(path,digest);
        };
        for (const auto* refused : {old_v3,wrong_signature}) {
            bool failed=false;
            try {
                auto invalid=PreparedMuxProcess::start_lookup_transport_fixture(pin(refused),Clock::now()+2s);
            } catch (const std::exception&) { failed=true; }
            require(failed,"prepared V4 incorrectly authenticated a legacy/wrong SDK role");
        }
        const auto reviewed = pin(compiled);
        sqlite3* db = nullptr;
        const auto opened = sqlite3_open(":memory:",&db);
        std::unique_ptr<sqlite3,decltype(&sqlite3_close)> close(db,sqlite3_close);
        require(opened==SQLITE_OK && sqlite3_exec(db,"CREATE TABLE catalog(key INTEGER PRIMARY KEY,value INTEGER);"
                "INSERT INTO catalog VALUES(7,-42)",nullptr,nullptr,nullptr)==SQLITE_OK,
                "prepared lookup fixture catalog creation failed");
        sqlite3_int64 size=0;
        std::unique_ptr<unsigned char,decltype(&sqlite3_free)> bytes(sqlite3_serialize(db,"main",&size,0),sqlite3_free);
        require(bytes && size>0 && size<=static_cast<sqlite3_int64>(private_lookup::catalog_limit),"bad prepared catalog");
        const std::string catalog(reinterpret_cast<const char*>(bytes.get()),static_cast<std::size_t>(size));
        close.reset();
        enum class Scenario { Healthy, CancelReuse, CancelStop };
        for (const auto scenario : {Scenario::Healthy,Scenario::CancelReuse,Scenario::CancelStop}) {
            // Create only the authenticated child and a single supervisor
            // socket. All native SQLite authority remains with the host.
            const auto startup=Clock::now()+2s;
            auto process=PreparedMuxProcess::start_lookup_transport_fixture(reviewed,startup);
            const auto pid=process.pid();
            const auto anchors=process.receive_anchors(startup);
            Pipe host_wire(process.release_socket(),worker::PeerRole::Host,Clock::now()+3s);
            auto provider=Gate::open(catalog,static_cast<std::uint64_t>(pid));
            struct Unhold { ~Unhold() { Gate::release(); } } unhold;
            Host broker(provider);
            struct Prior {
                wire::Admission admitted;
                std::uint64_t sequence;
                std::vector<std::uint8_t> terminal;
            };
            std::optional<Prior> prior;
            unsigned count=10;
            const unsigned requests=scenario==Scenario::Healthy ? 2 : scenario==Scenario::CancelReuse ? 3 : 1;

            for (unsigned i=0;i<requests;++i) {
                const bool cancel=scenario!=Scenario::Healthy && i==0;
                const bool busy=scenario==Scenario::CancelReuse && i==1;
                const MuxKey route{0,i+1};
                require(host_wire.begin(route) && process.pid()==pid,"prepared lookup respawned or wrong outer generation");
                if (scenario==Scenario::CancelReuse && i==2) {
                    Gate::release();
                    require(Gate::wait([&] { return !broker.physical_debt(); }),
                            "prepared successor waited on unreleased physical debt");
                }
                const auto sample=worker::MuxClock::now();
                require(sample.has_value(),"prepared lookup host lacks monotonic time");
                const auto original=Clock::now()+1600ms;
                const auto grant=worker::MuxClock::remaining(anchors.at(i),*sample+1'600'000'000ULL);
                require(grant.has_value(),"prepared lookup host could not make fresh anchored original deadline");
                nvm::ServerRequest head;
                head.method="POST"; head.target="/?lookup"; head.body_length=1;
                host_wire.send(FrameKind::Assign,worker::encode_assign(head),grant);
                const std::array<std::uint8_t,1> staged{static_cast<std::uint8_t>('c'+i)};
                host_wire.send(FrameKind::BodyChunk,staged);
                host_wire.send(FrameKind::BodyEnd);
                const auto marker=host_wire.read(FrameKind::Call);
                const auto admitted=admission(marker);
                if (prior) {
                    const auto& previous=prior->admitted;
                    require(admitted.outer.generation==previous.outer.generation+1 &&
                            admitted.domain==previous.domain && admitted.slot==previous.slot &&
                            admitted.generation==previous.generation+1 && admitted.task!=previous.task &&
                            admitted.scope!=previous.scope && admitted.minimum_sequence>previous.minimum_sequence,
                            "prepared lookup lost retained VM or reused old task/scope receipt");
                }
                host_wire.send(FrameKind::Return,marker.frame.body);
                const auto lookup=host_wire.read(FrameKind::Call);
                const worker::MuxPacket packet{route,Direction::WorkerToHost,0,FrameKind::Call,lookup.frame.body,lookup.deadline};
                const auto checked=wire::decode_call(packet,admitted);
                const unsigned reads=Gate::reads();
                require(checked && checked->key==7 &&
                        broker.accept(packet,admitted,provider.generation(),original)==
                            (busy ? Host::Intake::Refused : Host::Intake::Staged),
                        "real prepared App lookup used wrong provider capacity");
                if (busy) {
                    require(reads==1 && Gate::reads()==reads && broker.physical_debt(),
                            "old wire/VM close refunded a held SQLite job");
                } else {
                    require(Gate::wait([&] { return Gate::reads()==reads+1; }),
                            "real prepared App lookup did not reach host SQLite");
                }
                if (prior) {
                    // One benign stored terminal frame from the retired lane,
                    // not attacker-driven input or a new capability. Deliver it
                    // before current Return to test real socket stale filtering.
                    const worker::MuxPacket old{prior->admitted.outer,Direction::HostToWorker,
                                               prior->sequence,FrameKind::Return,prior->terminal};
                    const worker::MuxPacket wrong{route,Direction::HostToWorker,host_wire.sequence,
                                                  FrameKind::Return,prior->terminal};
                    require(!wire::decode_reply(wrong,route,checked->id),"old inner receipt matched new outer generation");
                    const auto old_bytes=worker::encode_mux(old);
                    require(!old_bytes.empty(),"retired fixture Return did not encode for stale check");
                    write_test_bytes(host_wire,old_bytes);
                }
                if (cancel) {
                    require(broker.revoke(route,checked->id),"prepared lookup host failed exact revoke");
                    host_wire.send(FrameKind::Cancel);
                    require(broker.flush(route,[](auto,auto) { return Host::Send::Backpressure; })==Host::Flush::Backpressure,
                            "prepared lookup cancelled mailbox was not held");
                } else if (!busy) Gate::release();
                std::uint64_t terminal_sequence=0;
                std::vector<std::uint8_t> terminal;
                require(Gate::wait([&] {
                    return broker.flush(route,[&](worker::MuxKey key,std::span<const std::uint8_t> bytes) {
                        require(key==route,"prepared lookup Reply owner mismatch");
                        const auto sequence=host_wire.sequence;
                        const auto queued=host_wire.try_queue({key,Direction::HostToWorker,sequence,FrameKind::Return,bytes});
                        if (queued==worker::MuxResult::Backpressure) return Host::Send::Backpressure;
                        require(queued==worker::MuxResult::Accepted,"prepared lookup Reply not queued");
                        terminal_sequence=sequence;
                        terminal.assign(bytes.begin(),bytes.end());
                        return Host::Send::Queued;
                    })==Host::Flush::Queued;
                }),"prepared host lookup Return failed");
                host_wire.flush();
                const auto reply=worker::decode_head(host_wire.read(FrameKind::Head).frame.body);
                require(reply && reply->status==(cancel?503:200),"prepared child synthesized incorrect result");
                if (!cancel) {
                    ++count;
                    const auto chunk=host_wire.read(FrameKind::BodyChunk).frame.body;
                    const std::string expected="/?lookup:"+std::to_string(count)+":1:"+std::to_string(staged[0])+
                                               (busy?":error:17|done":":value:-42|done");
                    require(std::string(chunk.begin(),chunk.end())==expected,
                            "actual child App lost retained state, body or typed SQLite answer");
                }
                (void)host_wire.read(FrameKind::BodyEnd);
                (void)host_wire.read(FrameKind::Done);
                require(host_wire.retire() && process.pid()==pid,"prepared logical route failed exact wire retirement");
                if (cancel || busy) require(broker.physical_debt(),"prepared logical route completion lost physical debt");
                prior.emplace(Prior{admitted,terminal_sequence,std::move(terminal)});
            }
            require(::shutdown(host_wire.stream.descriptor(),SHUT_WR)==0 &&
                    process.reap_until(Clock::now()+1s) && process.pid()<0,
                    "prepared lookup child did not drain the same PID after the final route");
            broker.disconnect();
            if (scenario==Scenario::CancelStop)
                require(broker.physical_debt(),"prepared process reap repaid held SQLite debt");
            Gate::release();
            require(Gate::wait([&] { return !broker.physical_debt(); }),"prepared lookup host leaked physical debt");
        }
        std::cout << "authenticated retained child: sequential SDK V4/NWM2 generations, host SQLite Busy and signed recovery\n";
    }


    static void v4_escrow(std::shared_ptr<const nvr::Image> image) {
        using namespace std::chrono_literals;
        namespace w=worker;
        namespace wire=scoped_lookup_wire;
        using App=ReviewedScopedLookupApp;
        using Gate=private_lookup::OwnerProbe;
        using Host=private_lookup::Relay;
        using Lease=ScopedStreamLease;
        using Kind=nvm::Event::Kind;
        constexpr auto quota=ScopedStreamProfileV2::request_steps, root=std::uint64_t{1024};
        constexpr auto credit=quota+root+2048; // One full concurrent allowance, not two.
        const auto due=Clock::now()+2s;
        {
            App refused(image,App::PermitMode::Immediate,App::InitialEscrow{quota+root-1,root});
            require(!refused.prepare_until(due) && !refused.enqueue_stream("/?peer",due,"x"),
                    "invalid first escrow opened App admission");
        }
        App app(std::move(image),App::PermitMode::Immediate,App::InitialEscrow{credit,root});
        require(app.prepare_until(due),"V4 App did not prove canonical quiescent pre-first-Receive escrow");
        const auto initial=app.escrow_cut();
        require(initial && initial->hard==ScopedStreamProfileV2::lifetime_steps &&
                initial->service==root && !initial->reserved && !initial->active &&
                initial->window-initial->charged==credit,"V4 escrow changed startup or hard bounds");

        sqlite3* db=nullptr;
        const auto opened=sqlite3_open(":memory:",&db);
        std::unique_ptr<sqlite3,decltype(&sqlite3_close)> close(db,sqlite3_close);
        require(opened==SQLITE_OK && sqlite3_exec(db,"CREATE TABLE catalog(key INTEGER PRIMARY KEY,value INTEGER);"
                "INSERT INTO catalog VALUES(7,-42)",nullptr,nullptr,nullptr)==SQLITE_OK,"V4 escrow catalog setup");
        sqlite3_int64 size=0;
        std::unique_ptr<unsigned char,decltype(&sqlite3_free)> data(sqlite3_serialize(db,"main",&size,0),sqlite3_free);
        require(data && size>0 && size<=static_cast<sqlite3_int64>(private_lookup::catalog_limit),
                "V4 escrow catalog pin size");
        close.reset();
        auto provider=Gate::open({reinterpret_cast<const char*>(data.get()),static_cast<std::size_t>(size)});
        struct Unhold { ~Unhold() {Gate::release();} } unhold;
        Host broker(provider);
        const auto b=app.enqueue_stream("/?lookup",due,"b");
        require(b && b->writer->claim_writer() && app.assign_next(),"B did not receive exact reserved VM scope");
        const auto assigned=app.last_assignment(b->key);
        const auto minted=app.escrow_cut();
        require(assigned && minted && minted->active==1 && minted->reserved==quota && minted->window==initial->window,
                "B was not fully escrowed before any guest work");
        std::optional<VM::Offer> lookup;
        bool cancelled=false;
        auto step=[&] {
            const auto e=app.advance();
            if (!e || e->kind==Kind::Waiting || e->kind==Kind::Poll || app.is(*e,Op::Receive)) return;
            require(!e->timer && e->kind!=Kind::Completed && e->kind!=Kind::Trapped,
                    "V4 escrow VM unexpectedly ended or used a timer");
            if (e->kind==Kind::Cancel) {
                require(lookup && !cancelled && e->sequence==lookup->receipt.sequence && app.consume_cancel(),
                        "V4 escrow saw wrong canonical cancel");
                cancelled=true;
            } else if (app.is(*e,Op::Permit)) require(app.permit(),"V4 scoped Permit rejected");
            else if (app.is(*e,Op::Lookup)) {
                require(!lookup,"refused or lookup-free route reached actual provider");
                lookup=app.stage_lookup();
                require(lookup && lookup->receipt.request==b->key && lookup->receipt.owner==assigned->owner,
                        "V4 escrow effect lacks exact B scope");
            } else require(app.offer_stream(),"V4 escrow real writer refused");
        };
        auto until=[&](auto ready,const char* error) {
            for (std::size_t turns=0;turns<2048 && Clock::now()<due;++turns) {
                if (ready()) return;
                step();
            }
            require(false,error);
        };
        until([&]{return lookup.has_value();},"B did not park actual Lookup");
        const w::MuxKey outer{0,1};
        const auto& r=lookup->receipt;
        const wire::Identity id{1,r.request.slot,r.request.domain,r.request.generation,r.owner.task,r.owner.scope,r.sequence};
        const wire::Admission admission{outer,1,id.slot,id.domain,id.generation,id.task,id.scope,assigned->sequence};
        require(app.bridge().bind(outer,1,*lookup) && app.bridge().pump(outer,0,[&](const auto& packet) {
            return broker.accept(packet,admission,provider.generation(),lookup->deadline)==Host::Intake::Staged
                ? w::MuxResult::Accepted : w::MuxResult::Protocol;
        })==ScopedLookupChildBridge::Send::Queued && Gate::wait(Gate::read) && broker.physical_debt() && Gate::reads()==1,
            "B did not acquire an independent real pinned SQLite physical ticket");

        // Equality on the authoritative saved task/scope/sequence, not an
        // inference from silence on a socket or a missing assignment count.
        const auto receiver=[&]() -> std::optional<std::array<std::uint64_t,3>> {
            const auto receipts=app.receives();
            if (!receipts) return {};
            for (const auto& parked:*receipts)
                if (parked) return std::array{parked->task,parked->scope,parked->sequence};
            return {};
        };
        const auto idle=receiver();
        const auto a=app.enqueue_stream("/?lookup",due,"a");
        const auto before=app.escrow_cut();
        require(idle && a && a->key.slot!=b->key.slot && before && !app.admission_refusal(a->key) &&
                !app.assign_next() && !app.last_assignment(a->key),
                "A consumed B's full allowance or woke a second receiver");
        const auto still=receiver();
        const auto after=app.escrow_cut();
        require(still && still==idle &&
                after && after->charged==before->charged && after->active==before->active &&
                after->reserved==before->reserved && after->service==before->service && broker.physical_debt() &&
                !a->writer->take(),"credit refusal altered saved Receive, charged steps, or physical authority");
        const auto refusal=app.admission_refusal(a->key);
        require(refusal && refusal->attempted_receive.kind==VM::R::Receipt::Kind::Assign &&
                refusal->attempted_receive.request==a->key && refusal->original_deadline==due &&
                std::array{refusal->attempted_receive.owner.task,refusal->attempted_receive.owner.scope,
                           refusal->attempted_receive.sequence}==*idle &&
                !app.take_stream(a->key),"mint denial is not an exact retained pre-delivery witness");
        auto wrong=*refusal;
        ++wrong.attempted_receive.sequence;
        require(!app.settle_admission_refusal(wrong) && app.admission_refusal(a->key)==refusal,
                "stale attempted receiver retired the true capacity refusal");
        until([&]{return app.settle_admission_refusal(*refusal);},"A did not retire the exact local refusal");
        require(!app.take_admission_refusal(a->key) && a->writer->terminal()==Lease::Terminal::AbortedBeforePublication,
                "credit refusal was replayable or published a writer");

        // Only A's lane can recycle while B still owns real SQL. The same
        // Receive can legitimately be selected again for a different request,
        // but the old generation's witness can no longer change authority.
        const auto next=app.enqueue_stream("/?lookup",due,"z");
        require(next && next->key.slot==a->key.slot && next->key.generation>a->key.generation &&
                !app.assign_next() && !app.last_assignment(next->key),"successor did not make an independent mint attempt");
        const auto next_refusal=app.admission_refusal(next->key);
        require(next_refusal && !app.settle_admission_refusal(*refusal) &&
                next_refusal->attempted_receive.request==next->key &&
                next_refusal->attempted_receive.owner==refusal->attempted_receive.owner &&
                next_refusal->attempted_receive.sequence==refusal->attempted_receive.sequence &&
                broker.physical_debt() && Gate::reads()==1,"stale A witness affected a fresh generation or B");
        until([&]{return app.settle_admission_refusal(*next_refusal);},"fresh refusal could not retire");

        const auto pre_cancel=app.escrow_cut();
        require(pre_cancel && broker.revoke(outer,id) && app.bridge().cancel(outer),"exact B Lookup revocation failed");
        const auto while_cancel=app.escrow_cut();
        require(while_cancel && while_cancel->active==1 && while_cancel->reserved==pre_cancel->reserved &&
                while_cancel->charged==pre_cancel->charged && broker.physical_debt(),
                "logical Cancel released VM scope escrow or physical SQLite debt before closure");
        require(broker.flush(outer,[&](w::MuxKey key,std::span<const std::uint8_t> bytes){
            const auto packet=w::MuxPacket{key,w::Direction::HostToWorker,1,w::FrameKind::Return,bytes};
            const auto reply=wire::decode_reply(packet,outer,id);
            require(reply && reply->result==wire::Result{wire::Error::Cancelled} &&
                    app.bridge().receive(packet)==VM::Return::Retired &&
                    app.bridge().receive(packet)==VM::Return::Stale,
                    "original logical B cancellation did not settle one typed Return");
            return Host::Send::Queued;
        })==Host::Flush::Queued,"original B cancellation Return was not queued");
        std::optional<Lease::Terminal> b_end;
        until([&]{
            if (!b_end) b_end=app.take_stream(b->key);
            const auto cut=app.escrow_cut();
            return b_end && cut && !cut->active && !cut->reserved;
        },"actual B structured scope never closed its escrow");
        require(cancelled && *b_end==Lease::Terminal::AbortedBeforePublication && !b->writer->take() &&
                broker.physical_debt() && provider.occupied() && !broker.take_physical_ready() && Gate::reads()==1,
                "logical B retirement repaid physical debt or published response");

        const auto closed=app.escrow_cut();
        const auto c=app.enqueue_stream("/?peer",due,"c");
        require(closed && closed->window==initial->window && closed->charged>initial->charged &&
                c && c->writer->claim_writer() && app.assign_next(),"unused scope escrow did not permit real C");
        const auto c_owner=app.last_assignment(c->key);
        require(c_owner && !c->writer->take(),"C output appeared before guest authorization");
        std::string body;
        unsigned ops=0;
        until([&] {
            if (const auto o=c->writer->take()) {
                const auto k=std::array{Lease::Kind::Open,Lease::Kind::Chunk,Lease::Kind::Chunk,Lease::Kind::Finish}.at(ops);
                require(o->receipt.kind==k && o->receipt.scope==c_owner->owner && o->receipt.request==c->key &&
                        c->writer->authorize(o->receipt) && c->writer->complete(o->receipt,true),
                        "C exact physical writer receipt refused");
                body+=o->bytes;
                ++ops;
            }
            return ops==4;
        },"real C writer did not complete");
        require(body=="/?peer:11:1:99:no-lookup|done" && broker.physical_debt() && Gate::reads()==1,
                "C reused canceled guest state or repaid B's original physical job");
        Gate::release();
        std::optional<private_lookup::Route> physical;
        require(Gate::wait([&]{
            if (!physical) physical=broker.take_physical_ready();
            return physical && !broker.physical_debt();
        }) && physical->process==provider.generation() && physical->slot==outer.slot &&
                physical->generation==outer.generation && physical->scope==r.owner.scope &&
                !broker.take_physical_ready(),"B original physical receipt was missing, duplicated or stale");
        std::optional<Lease::Terminal> end;
        until([&]{
            if (!end) end=app.take_stream(c->key);
            const auto cut=app.escrow_cut();
            return end && cut && !cut->active && !cut->reserved;
        },"C escrow not settled on structured closure");
        require(*end==Lease::Terminal::Complete && app.drain_idle_until(due)==App::Drain::Completed,
                "escrow App did not cleanly complete bounded idle drain");
        std::cout << "real V4 pre-Receive escrow refusal; canonical B cancellation; C on unchanged window and real SQLite physical retirement\n";
    }

    static void controlled_permit(std::shared_ptr<const nvr::Image> image) {
        using App=ReviewedScopedLookupApp;
        using Writer=ScopedStreamLease;
        using Kind=nvm::Event::Kind;
        using namespace std::chrono_literals;
        const auto cutoff=Clock::now()+2s;
        App app(std::move(image),App::PermitMode::Controlled);
        require(app.prepare_until(cutoff),"controlled Permit App not ready");
        const auto a=app.enqueue_stream("/?lookup",cutoff,"a");
        const auto b=app.enqueue_stream("/?peer",cutoff,"b");
        require(a && b && a->key!=b->key && a->writer->claim_writer() && b->writer->claim_writer(),
                "controlled Permit independent admissions missing");
        std::optional<App::ParkedPermit> pa,pb,pc;
        std::optional<ScopedAppStreams::Admission> c;
        bool cancel_a=false;
        auto step=[&] {
            (void)app.assign_next();
            const auto event=app.advance();
            if (!event || event->kind==Kind::Poll || event->kind==Kind::Waiting || app.is(*event,Op::Receive)) return;
            require(!event->timer && event->kind!=Kind::Trapped && event->kind!=Kind::Completed,
                    "controlled Permit App ended early");
            if (event->kind==Kind::Cancel) {
                require(pa && !cancel_a && event->sequence==pa->permit.sequence &&
                        !app.consume_cancel() && app.consume_parked_permit_cancel(*pa) &&
                        !app.consume_parked_permit_cancel(*pa),"controlled Permit canonical Cancel attribution wrong");
                cancel_a=true;
            } else if (app.is(*event,Op::Permit)) {
                require(!app.permit(),"legacy auto-Permit bypassed controlled mode");
                require(!app.park_current_permit({a->key.domain,a->key.generation,UINT32_MAX}),
                        "invalid slot stole canonical Permit");
                if (!pa) pa=app.park_current_permit(a->key);
                if (!pb) pb=app.park_current_permit(b->key);
                if (!pc && c) pc=app.park_current_permit(c->key);
                require((pa && pa->permit.sequence==event->request.sequence) ||
                        (pb && pb->permit.sequence==event->request.sequence) ||
                        (pc && pc->permit.sequence==event->request.sequence),
                        "real VM Permit not bound to exact prepared owner");
            } else {
                require(!app.is(*event,Op::Lookup) && app.offer_stream(),
                        "an undecided or revoked route escaped to provider/output");
            }
        };
        auto until=[&](auto&& test,const char* problem) {
            for (std::size_t turn=0;turn<2048 && Clock::now()<cutoff;++turn) {
                if (test()) return;
                step();
            }
            require(false,problem);
        };
        until([&]{return pa && pb;},"canonical independent Permits did not park");
        require(pa->receive.request==a->key && pb->receive.request==b->key &&
                pa->permit.owner==pa->receive.owner && pb->permit.owner==pb->receive.owner &&
                pa->permit.owner.task!=pb->permit.owner.task && pa->permit.owner.scope!=pb->permit.owner.scope &&
                pa->permit.sequence!=pa->receive.sequence && pb->permit.sequence!=pb->receive.sequence &&
                pa->deadline==cutoff && pb->deadline==cutoff && app.bridge().quiescent() &&
                !a->writer->take() && !b->writer->take(),"Permit did not prove genuine distinct parked custody");
        auto spoof=*pa;
        spoof.permit.sequence=pa->receive.sequence;
        auto mixed=*pa;
        mixed.permit.owner=pb->permit.owner;
        require(!app.grant_parked_permit(spoof) && !app.abort_parked_permit(mixed) &&
                !app.take_aborted_permit(*pa) && !app.take_stream(a->key) &&
                app.drain_idle_until(cutoff)==App::Drain::Busy,"foreign/stale or unretired Permit authorized");
        require(app.grant_parked_permit(*pb) && !app.grant_parked_permit(*pb) &&
                !app.abort_parked_permit(*pb),"a committed Grant could be retracted or duplicated");

        struct Body {
            std::vector<Writer::Kind> ops;
            std::string bytes;
            std::optional<Writer::Receipt> held;
        };
        auto writer=[&](const auto& admission,const auto& permit,Body& out,bool hold_finish) {
            if (out.held || out.ops.size()==4) return;
            const auto offer=admission.writer->take();
            if (!offer) return;
            const auto& r=offer->receipt;
            const auto expected=std::array{Writer::Kind::Open,Writer::Kind::Chunk,Writer::Kind::Chunk,
                                           Writer::Kind::Finish}.at(out.ops.size());
            require(r.request==admission.key && r.scope==permit.permit.owner && r.kind==expected &&
                    admission.writer->authorize(r),"controlled Permit peer writer ownership wrong");
            out.ops.push_back(r.kind);
            out.bytes+=offer->bytes;
            if (hold_finish && r.kind==Writer::Kind::Finish) out.held=r;
            else require(admission.writer->complete(r,true),"real writer receipt failed");
        };
        Body first;
        until([&]{writer(*b,*pb,first,true);return first.held.has_value();},
              "B did not make progress while A still parked");
        require(first.bytes=="/?peer:11:1:98:no-lookup|done" && !a->writer->take() &&
                app.bridge().quiescent() && app.abort_parked_permit(*pa) && !app.grant_parked_permit(*pa) &&
                !app.abort_parked_permit(*pa) && !app.take_aborted_permit(*pa),
                "abort did not leave pending VM Cancel and exact independent writer");
        until([&]{return app.take_aborted_permit(*pa);},"canonical A scope did not retire after Abort");
        require(cancel_a && a->writer->terminal()==Writer::Terminal::AbortedBeforePublication &&
                !a->writer->take() && b->writer->owns_physical(*first.held) &&
                app.bridge().quiescent(),"A Abort corrupted peer or authorized an effect");
        c=app.enqueue_stream("/?peer",cutoff,"c");
        require(c && c->key.slot==a->key.slot && c->key.generation>a->key.generation &&
                c->writer->claim_writer(),"only retired A slot did not recycle");
        until([&]{return pc.has_value();},"C did not park fresh Permit");
        require(!app.abort_parked_permit(*pa) && !app.grant_parked_permit(*pa) &&
                !app.take_aborted_permit(*pa) && pc->permit.request==c->key &&
                pc->permit.owner!=pa->permit.owner && app.grant_parked_permit(*pc),
                "A decision could reach fresh C");
        require(b->writer->complete(*first.held,true),"B could not complete after A Abort");
        Body next;
        until([&]{writer(*c,*pc,next,false);return next.ops.size()==4;},"C real writer did not finish");
        require(next.bytes=="/?peer:12:1:99:no-lookup|done","A altered exact compiled fixture state or C bytes");
        std::optional<Writer::Terminal> tb,tc;
        until([&]{
            if (!tb) tb=app.take_stream(b->key);
            if (!tc) tc=app.take_stream(c->key);
            return tb && tc;
        },"B/C scope or writer did not retire");
        require(*tb==Writer::Terminal::Complete && *tc==Writer::Terminal::Complete &&
                app.drain_idle_until(cutoff)==App::Drain::Completed,
                "controlled Permit did not reach checked App Completed(0)");
        std::cout << "canonical V4 Receive/Permit distinct; exact Abort; B/C writer bytes and reuse; Completed(0); no wire/SQL/HTTP in this case\n";
    }

    static void owned_stream_overlap(ScopedLookupProfileV4 profile) {
        using namespace std::chrono_literals;
        namespace w = worker;
        namespace wire = scoped_lookup_wire;
        using Host = private_lookup::Relay;
        using Gate = private_lookup::OwnerProbe;
        using Lease = ScopedStreamLease;

        sqlite3* db = nullptr;
        const auto opened=sqlite3_open(":memory:",&db);
        std::unique_ptr<sqlite3,decltype(&sqlite3_close)> close(db,sqlite3_close);
        require(opened==SQLITE_OK && sqlite3_exec(db,"CREATE TABLE catalog(key INTEGER PRIMARY KEY,value INTEGER);"
                "INSERT INTO catalog VALUES(7,-42)",nullptr,nullptr,nullptr)==SQLITE_OK,"overlap catalog setup failed");
        sqlite3_int64 size=0;
        std::unique_ptr<unsigned char,decltype(&sqlite3_free)> bytes(sqlite3_serialize(db,"main",&size,0), sqlite3_free);
        require(bytes && size>0 && size<=static_cast<sqlite3_int64>(private_lookup::catalog_limit),"overlap catalog too large");
        close.reset();
        auto provider=Gate::open({reinterpret_cast<const char*>(bytes.get()),static_cast<std::size_t>(size)});
        struct Unhold { ~Unhold() { Gate::release(); } } unhold;
        Host broker(provider);
        VM vm(std::move(profile),VM::Output::ScopedWriter);

        // Each connection-output owner runs on its own bounded fixture thread.
        // No VM pointer or provider authority enters either writer.
        struct Sink {
            std::future<std::string> result;
            std::jthread thread;
        };
        const auto writer = [](const ScopedAppStreams::Admission& admitted,VM::R::Origin scope) {
            std::promise<std::string> done;
            auto result=done.get_future();
            std::jthread thread([writer=admitted.writer,key=admitted.key,scope,done=std::move(done)](std::stop_token stop) mutable {
                try {
                    require(writer->claim_writer(),"could not claim exact connection writer");
                    std::string text;
                    bool open=false;
                    std::uint64_t previous=0;
                    while (!stop.stop_requested()) {
                        if (auto offer=writer->take()) {
                            const auto& receipt=offer->receipt;
                            require(receipt.request==key && receipt.scope==scope && receipt.sequence>previous &&
                                    writer->authorize(receipt),"writer received another scope or out-of-order receipt");
                            previous=receipt.sequence;
                            if (receipt.kind==Lease::Kind::Open) {
                                require(!open && offer->bytes.empty(),"unexpected owned Open");
                                open=true;
                            } else if (receipt.kind==Lease::Kind::Chunk) {
                                require(open && !offer->bytes.empty() && offer->bytes.size()<=Lease::bytes_limit-text.size(),
                                        "unexpected owned Chunk");
                                text+=offer->bytes;
                            } else require(open && offer->bytes.empty(),"unexpected owned Finish");
                            require(writer->complete(receipt,true),"owned writer did not physically acknowledge");
                            if (receipt.kind==Lease::Kind::Finish) {
                                done.set_value(std::move(text));
                                return;
                            }
                        } else std::this_thread::sleep_for(1ms);
                    }
                    throw std::runtime_error("writer stopped before scoped Finish");
                } catch (...) { done.set_exception(std::current_exception()); }
            });
            return Sink{std::move(result),std::move(thread)};
        };
        std::optional<VM::Offer> lookup;
        auto drive=[&](auto done) {
            const auto bound=Clock::now()+2s;
            while (!done() && Clock::now()<bound) {
                if (const auto e=vm.advance()) {
                    require(!e->timer && e->kind!=nvm::Event::Kind::Trapped && e->kind!=nvm::Event::Kind::Completed,
                            "overlap VM failed or used an unsupported timer");
                    if (vm.is(*e,Op::Receive)) (void)vm.assign_next();
                    else if (vm.is(*e,Op::Permit)) require(vm.permit(),"overlap failed actual Permit");
                    else if (vm.is(*e,Op::Lookup)) {
                        require(!lookup,"lookup-free peer attempted SQLite");
                        lookup=vm.stage_lookup();
                        require(lookup.has_value(),"overlap failed to stage real scoped lookup");
                    } else if (e->kind==nvm::Event::Kind::HostRequest)
                        require(vm.offer_stream(),"overlap VM failed to offer owner-confined output");
                    else if (e->kind==nvm::Event::Kind::Cancel)
                        throw std::runtime_error("one live route unexpectedly cancelled a peer");
                    else if (e->kind==nvm::Event::Kind::Waiting) std::this_thread::sleep_for(1ms);
                }
            }
            require(done(),"overlap failed to finish within bounded owner turns");
        };

        const auto a=vm.enqueue_stream("/?lookup",Clock::now()+2s,"c");
        require(a.has_value() && !vm.enqueue("/?lookup",Clock::now()+1s,"bad"),"overlap output configuration leaked old raw mode");
        (void)vm.assign_next();
        drive([&] { return lookup.has_value(); });
        const auto work=*lookup;
        const auto admission_a=vm.last_assignment(a->key);
        require(admission_a && work.key==7 && work.receipt.request==a->key && work.receipt.owner==admission_a->owner,
                "A did not park an exact live lookup");
        auto writer_a=writer(*a,admission_a->owner);
        const w::MuxKey routed_a{0,1};
        const auto& ar=work.receipt;
        const wire::Identity id{1,ar.request.slot,ar.request.domain,ar.request.generation,ar.owner.task,ar.owner.scope,ar.sequence};
        const wire::Admission host_admission{routed_a,1,id.slot,id.domain,id.generation,id.task,id.scope,admission_a->sequence};
        const auto call=wire::encode(wire::Call{id,work.key});
        require(broker.accept({routed_a,w::Direction::WorkerToHost,0,w::FrameKind::Call,call},host_admission,
                              provider.generation(),work.deadline)==Host::Intake::Staged &&
                Gate::wait(Gate::read) && broker.physical_debt(),
                "A SQLite post-query publication did not remain physically held");

        const auto b=vm.enqueue_stream("/?peer",Clock::now()+2s,"d");
        require(b && b->key.slot!=a->key.slot && b->key.domain==a->key.domain && a->writer!=b->writer,
                "B did not admit independent route and writer in same execution");
        (void)vm.assign_next();
        std::optional<VM::R::Receipt> admission_b;
        drive([&] {
            admission_b=vm.last_assignment(b->key);
            return admission_b.has_value();
        });
        require(admission_b->owner.task!=admission_a->owner.task && admission_b->owner.scope!=admission_a->owner.scope,
                "two admitted routes shared task/scope authority");
        auto writer_b=writer(*b,admission_b->owner);
        drive([&] { return writer_b.result.wait_for(0ms)==std::future_status::ready; });
        require(writer_b.result.get()=="/?peer:11:1:100:no-lookup|done" &&
                b->writer->terminal()==Lease::Terminal::Complete &&
                a->writer->terminal()==Lease::Terminal::Pending &&
                writer_a.result.wait_for(0ms)!=std::future_status::ready && broker.physical_debt() &&
                broker.flush(routed_a,[](auto,auto) { return Host::Send::Queued; })==Host::Flush::Pending,
                "B neither produced useful output nor left A's wire/provider/writer ownership intact");

        std::optional<Lease::Terminal> retired_b;
        drive([&] {
            if (!retired_b) retired_b=vm.take_stream(b->key);
            return retired_b.has_value();
        });
        require(*retired_b==Lease::Terminal::Complete && broker.physical_debt() && !vm.take_stream(a->key),
                "B physical Finish incorrectly freed A");
        Gate::release();
        require(Gate::wait([&] {
            return broker.flush(routed_a,[&](w::MuxKey key,std::span<const std::uint8_t> data) {
                const auto reply=wire::decode_reply({key,w::Direction::HostToWorker,0,w::FrameKind::Return,data},routed_a,id);
                require(reply && vm.complete(work,reply->result)==VM::Return::Delivered,
                        "original A did not receive exact SQLite result");
                return Host::Send::Queued;
            })==Host::Flush::Queued;
        }),"A provider did not publish signed result after release");
        drive([&] { return writer_a.result.wait_for(0ms)==std::future_status::ready; });
        require(writer_a.result.get()=="/?lookup:12:1:99:value:-42|done" &&
                a->writer->terminal()==Lease::Terminal::Complete && !broker.physical_debt(),
                "A lost its retained App state or independent owned Finish");
        std::optional<Lease::Terminal> retired_a;
        drive([&] {
            if (!retired_a) retired_a=vm.take_stream(a->key);
            return retired_a.has_value();
        });
        require(*retired_a==Lease::Terminal::Complete && Gate::reads()==1,"overlap did not retire both lanes exactly");
        std::cout << "two live SDK App scopes: real peer writer finished while A held host SQLite debt\n";
    }

    static void wire_bridge(ScopedLookupProfileV4 profile) {
        using Bridge = ScopedLookupChildBridge;
        namespace w = worker;
        namespace wire = scoped_lookup_wire;
        using Host = private_lookup::Relay;
        using Gate = private_lookup::OwnerProbe;

        sqlite3* db = nullptr;
        const int opened = sqlite3_open(":memory:", &db);
        std::unique_ptr<sqlite3, decltype(&sqlite3_close)> close(db, sqlite3_close);
        require(opened == SQLITE_OK && sqlite3_exec(db, "CREATE TABLE catalog(key INTEGER PRIMARY KEY,value INTEGER);"
                "INSERT INTO catalog VALUES(7,-42)", nullptr, nullptr, nullptr) == SQLITE_OK,
                "wire fixture could not prepare SQLite catalog");
        sqlite3_int64 size = 0;
        std::unique_ptr<unsigned char, decltype(&sqlite3_free)> bytes(sqlite3_serialize(db,"main",&size,0), sqlite3_free);
        require(bytes && size > 0 && size <= static_cast<sqlite3_int64>(private_lookup::catalog_limit),
                "wire fixture catalog out of bounds");
        close.reset();
        auto provider = Gate::open({reinterpret_cast<const char*>(bytes.get()),static_cast<std::size_t>(size)});
        struct Unhold { ~Unhold() { Gate::release(); } } unhold;
        Host host(provider);
        VM vm(std::move(profile));
        Bridge vm_wire(vm);
        w::WorkerMux mux({2,2048,4096,16,32,1,256});
        const auto enqueue = [&](const w::MuxPacket& packet) {
            const auto octets = w::encode_mux(packet);
            const auto accepted = mux.accept(octets,packet.direction);
            if (accepted == w::MuxResult::Accepted)
                require(mux.pop(packet.key,packet.direction).has_value(),"mux accepted but did not register packet");
            return accepted;
        };
        using enum w::Direction;
        using enum w::FrameKind;
        constexpr auto accepted = w::MuxResult::Accepted;
        nvm::ServerRequest head;
        head.method = "POST"; head.target = "/?lookup";
        const auto assign = w::encode_assign(head);
        const auto start = [&](w::MuxKey key) {
            require(enqueue({key,HostToWorker,0,Assign,assign}) == accepted &&
                    enqueue({key,HostToWorker,1,BodyEnd,{}}) == accepted,"mux fixture stage failed");
        };

        const auto unsent = lookup(vm);
        constexpr w::MuxKey unused{1,1};
        require(vm_wire.bind(unused,1,unsent) &&
                vm_wire.pump(unused,0,[](const auto&) { return w::MuxResult::Backpressure; }) == Bridge::Send::Backpressure &&
                vm_wire.cancel(unused) && !vm_wire.outstanding(unused) && !host.physical_debt(),
                "unqueued call made a wire tombstone or provider obligation");
        advance(vm,2048,[&](const auto& e) {
            if (e.kind != nvm::Event::Kind::Cancel) return false;
            require(e.sequence == unsent.receipt.sequence && vm.consume_cancel(),"unsent cancellation used another wait");
            return true;
        });
        closed(vm,unsent.receipt.request);

        constexpr w::MuxKey old{0,1};
        constexpr w::MuxKey next{0,2};
        const auto stage = [&](w::MuxKey key, const VM::Offer& offer) {
            start(key);
            require(vm_wire.bind(key,1,offer),"wrong child lookup binding");
            const auto& r = offer.receipt;
            const wire::Admission admitted{key,1,r.request.slot,r.request.domain,r.request.generation,r.owner.task,
                                           r.owner.scope,r.sequence-1};
            require(vm_wire.pump(key,0,[&](const w::MuxPacket& candidate) {
                const auto raw = w::encode_mux(candidate);
                const auto incoming = w::decode_mux(raw,WorkerToHost);
                if (!incoming || enqueue(candidate) != accepted ||
                    host.accept(*incoming,admitted,provider.generation(),offer.deadline) != Host::Intake::Staged)
                    return w::MuxResult::Protocol;
                return accepted;
            }) == Bridge::Send::Queued,"real mux Call did not reach SQLite owner");
            return wire::Identity{1,r.request.slot,r.request.domain,r.request.generation,r.owner.task,r.owner.scope,r.sequence};
        };
        const auto cancelled = lookup(vm);
        const auto id = stage(old,cancelled);
        require(Gate::wait(Gate::read) && host.revoke(old,id) &&
                enqueue({old,HostToWorker,2,Cancel,{}}) == accepted && vm_wire.cancel(old),
                "failed to cancel a real physically held lookup");
        advance(vm,2048,[&](const auto& e) {
            if (e.kind != nvm::Event::Kind::Cancel) return false;
            require(e.sequence == cancelled.receipt.sequence && vm.consume_cancel(),"queued cancellation used another wait");
            return true;
        });
        require(!vm.take(cancelled.receipt.request) && vm_wire.outstanding(old) && host.physical_debt(),
                "cancel prematurely reclaimed wire or SQLite debt");
        require(host.flush(old,[](auto,auto) { return Host::Send::Backpressure; }) == Host::Flush::Backpressure,
                "cancelled host Return was not retained across queue pressure");
        require(host.flush(old,[&](w::MuxKey key,std::span<const std::uint8_t> body) {
            const w::MuxPacket reply{key,HostToWorker,3,Return,body};
            require(enqueue(reply)==accepted && vm_wire.receive(reply)==VM::Return::Retired &&
                    vm_wire.receive(reply)==VM::Return::Stale,"cancelled Return woke VM or retired twice");
            return Host::Send::Queued;
        }) == Host::Flush::Queued && !vm_wire.outstanding(old) && host.physical_debt(),"wire close repaid SQLite debt");
        closed(vm,cancelled.receipt.request);
        const auto rejected = w::encode_head({503,{},0});
        require(enqueue({old,WorkerToHost,1,Head,rejected})==accepted &&
                enqueue({old,WorkerToHost,2,BodyEnd,{}})==accepted &&
                enqueue({old,WorkerToHost,3,Done,{}})==accepted && mux.retire(old),"old wire incarnation stayed live");
        Gate::release();
        require(Gate::wait([&] { return !host.physical_debt(); }),"actual SQLite debt did not quiesce");

        const auto good = lookup(vm);
        (void)stage(next,good);
        require(Gate::wait([&] {
            return host.flush(next,[&](w::MuxKey key,std::span<const std::uint8_t> body) {
                const w::MuxPacket reply{key,HostToWorker,2,Return,body};
                // Compare the wrong physical incarnation before committing the good bytes.
                const w::MuxPacket stale{old,HostToWorker,3,Return,body};
                require(vm_wire.receive(stale)==VM::Return::Stale && enqueue(reply)==accepted &&
                        vm_wire.receive(reply)==VM::Return::Delivered &&
                        vm_wire.receive(reply)==VM::Return::Stale,"successor received nonexact SQLite Return");
                return Host::Send::Queued;
            }) == Host::Flush::Queued;
        }) && !host.physical_debt(),"live SQLite Return did not retire");
        observe_value(vm,good);
        std::cout << "stock SDK VM / NWM2 / pinned SQLite same-process fixture: real signed result and cancellation ownership\n";
    }
#endif
};

} // namespace neura::server

namespace {
using namespace neura;
using namespace neura::server;
using namespace neura::server::worker;
namespace lookup = neura::server::scoped_lookup_wire;

void check(bool good, const char* message) {
    if (!good) throw std::runtime_error(message);
}

std::shared_ptr<nvr::Image> shape(unsigned version) {
    // Typed structural fixtures, not complete interpreted programs.
    using enum nvr::TypeKind;
    auto im = std::make_shared<nvr::Image>();
    im->transferable_layouts.emplace();
    im->types = {{Void}, {Unsigned,64}, {Unsigned,32}, {Text}, {Unsigned,8}, {List,0,4}, {Object,0,0}, {Signed,64}};
    im->layouts = {{nvr::absent, version == 2 ? std::vector<std::uint32_t>{1,3} : std::vector<std::uint32_t>{1,3,5}}};
    const std::string root = version == 2 ? "neura.service.scoped.stream." :
                             version == 3 ? "neura.service.scoped.duplex." : "neura.service.scoped.lookup.";
    im->imports = {{root+"receive",version,{},6,2}, {root+"permit",version,{1},0,2},
                   {root+"open",version,{1,2},0,2}, {root+"chunk",version,{1,3},0,2},
                   {root+"close",version,{1},0,2}};
    if (version == 4) im->imports.push_back({root+"read_i64",version,{1,1},7,2});
    return im;
}
template<class Try> void rejects(Try attempt, const char* message) {
    try { attempt(); } catch (const std::invalid_argument&) { return; } catch (const nvm::BindError&) { return; }
    throw std::runtime_error(message);
}
void profiles() {
    using Old = ScopedStreamProfileV2;
    using New = ScopedLookupProfileV4;
    const auto v2 = shape(2), v3 = shape(3), v4 = shape(4);
    check(!Old::verify(v2).duplex() && Old::verify(v2).operation(4) == Old::Operation::Close &&
          Old::verify_duplex(v3).duplex() && Old::verify_duplex(v3).operation(4) == Old::Operation::Close,
          "old five-import profile changed");
    rejects([&] { (void)Old::verify(v4); }, "v2 admitted v4");
    rejects([&] { (void)Old::verify_duplex(v4); }, "v3 admitted v4");
    for (const auto& old : {v2,v3}) rejects([&] { (void)New::verify(old); }, "v4 admitted old profile");
    check(New::verify(v4).operation(5) == New::Operation::Lookup, "exact lookup did not bind");
    std::swap(v4->imports[0], v4->imports[5]);
    check(New::verify(v4).operation(0) == New::Operation::Lookup, "lookup inferred from index");
    const auto allowed = v4->imports[0];
    auto bad = [&](nvr::Import denied) {
        v4->imports[0] = std::move(denied);
        rejects([&] { (void)New::verify(v4); }, "nonexact lookup shape was accepted");
        v4->imports[0] = allowed;
    };
    auto wrong = allowed;
    wrong.success_type = 1; bad(wrong); // same bits, wrong signedness
    wrong = allowed; wrong.parameter_types[0] = 2; bad(wrong);
    wrong = allowed; wrong.parameter_types[1] = 3; bad(wrong);
    wrong = allowed; wrong.error_type = 1; bad(wrong);
    wrong = allowed; wrong.interface_version = 3; bad(wrong);
    bad(v4->imports[1]); // duplicate real import cannot stand in for the lookup
    v4->imports.push_back(allowed);
    rejects([&] { (void)New::verify(v4); }, "extra import was accepted");
}
void envelopes() {
    const lookup::Identity id{2, 1, 17, 19, 21, 23, 25};
    const MuxKey outer{0, 1}; // outer and inner slots/generations may be distinct
    const lookup::Admission admission{outer, id.call, id.slot, id.domain, id.generation, id.task, id.scope, 24};
    const auto call = lookup::encode(lookup::Call{id, 7});
    const auto reply = lookup::encode(lookup::Reply{id, std::int64_t{-42}});
    MuxPacket inbound{outer, Direction::WorkerToHost, 0, FrameKind::Call, call};
    MuxPacket outbound{outer, Direction::HostToWorker, 1, FrameKind::Return, reply};
    const auto parsed = lookup::decode_call(inbound, admission);
    check(call.size()==60 && parsed && parsed->id==id && parsed->key==7, "bad scalar call");
    const auto answer = lookup::decode_reply(outbound, outer, id);
    check(reply.size()==64 && answer && std::get<std::int64_t>(answer->result)==-42, "bad signed value");
    auto rejected = [&](lookup::Admission wrong) { check(!lookup::decode_call(inbound,wrong), "accepted wrong admission"); };
    auto wrong = admission; ++wrong.outer.generation; rejected(wrong);
    wrong = admission; ++wrong.outer.slot; rejected(wrong);
    wrong = admission; ++wrong.slot; rejected(wrong);
    wrong = admission; ++wrong.domain; rejected(wrong);
    wrong = admission; ++wrong.generation; rejected(wrong);
    wrong = admission; ++wrong.scope; rejected(wrong);
    wrong = admission; ++wrong.task; rejected(wrong);
    wrong = admission; ++wrong.next_call; rejected(wrong);
    wrong = admission; ++wrong.minimum_sequence; rejected(wrong);
    auto stale = id; ++stale.sequence;
    check(!lookup::decode_reply(outbound,outer,stale), "return swapped VM sequence");
    stale = id; stale.call = 0;
    check(lookup::encode(lookup::Call{stale, 7}).empty() &&
          lookup::encode(lookup::Call{id, UINT64_MAX}).empty() &&
          lookup::encode(lookup::Reply{id, static_cast<lookup::Error>(100)}).empty(), "bad producer shape/size");

    std::vector<std::uint8_t> wrong_bytes = call;
    wrong_bytes.resize(call.size()+1);
    inbound.body = wrong_bytes; check(!lookup::decode_call(inbound,admission), "trailing call byte accepted");
    for (std::size_t size = 0; size < call.size(); ++size) {
        inbound.body = std::span(call).first(size);
        check(!lookup::decode_call(inbound,admission), "truncated Call accepted");
    }
    wrong_bytes = call; wrong_bytes[59] = 0x80; inbound.body = wrong_bytes;
    check(!lookup::decode_call(inbound,admission), "oversized catalog key accepted on wire");
    inbound.body = call; inbound.direction = Direction::HostToWorker;
    check(!lookup::decode_call(inbound,admission), "wrong Call direction accepted");
    inbound.direction = Direction::WorkerToHost;

    for (const auto code : {lookup::Error::NotFound, lookup::Error::Busy,
                           lookup::Error::Cancelled, lookup::Error::Rejected}) {
        auto encoded = lookup::encode(lookup::Reply{id, code});
        outbound.body = encoded;
        const auto error = lookup::decode_reply(outbound,outer,id);
        check(error && std::get<lookup::Error>(error->result)==code, "bad typed error");
        encoded[56] = 1;
        check(!lookup::decode_reply(outbound,outer,id), "error accepts success bits");
        encoded[56] = 0; encoded[52] = 99;
        check(!lookup::decode_reply(outbound,outer,id), "unknown error accepted");
    }
    wrong_bytes = reply; wrong_bytes.push_back(0);
    outbound.body = wrong_bytes; check(!lookup::decode_reply(outbound,outer,id), "trailing Return byte accepted");
    for (std::size_t size = 0; size < reply.size(); ++size) {
        outbound.body = std::span(reply).first(size);
        check(!lookup::decode_reply(outbound,outer,id), "truncated Return accepted");
    }

    // Exercise the existing outer protocol separately. Its ID and
    // direction/sequence checks do not replace the inner route/receipt checks.
    WorkerMux mux({2,2048,4096,16,32,1,256});
    nvm::ServerRequest request;
    request.method = "GET"; request.target = "/";
    const auto assignment = encode_assign(request);
    using enum Direction;
    using enum FrameKind;
    auto observe = [&](Direction d, std::uint64_t seq, FrameKind kind, std::span<const std::uint8_t> bytes) {
        return mux.accept(encode_mux({outer,d,seq,kind,bytes}),d);
    };
    constexpr auto ok = MuxResult::Accepted;
    check(observe(HostToWorker,0,Assign,assignment)==ok && observe(HostToWorker,1,BodyEnd,{})==ok &&
          observe(WorkerToHost,0,Call,call)==ok, "existing mux cannot carry lookup");
    const auto head = encode_head({200,{},0});
    check(observe(WorkerToHost,1,Head,head)==ok && observe(WorkerToHost,2,BodyEnd,{})==ok &&
          observe(WorkerToHost,3,Done,{})==MuxResult::Protocol, "Done overtook unmatched Call");
    check(observe(HostToWorker,2,Cancel,{})==ok &&
          observe(WorkerToHost,3,Done,{})==MuxResult::Protocol, "Cancel retired outer Call implicitly");
    auto mismatched = reply; ++mismatched[0];
    check(observe(HostToWorker,3,Return,mismatched)==MuxResult::Protocol &&
          observe(HostToWorker,3,Return,reply)==ok && observe(WorkerToHost,3,Done,{})==ok,
          "outer lifecycle did not require exact Return");
}

std::shared_ptr<const nvr::Image> load_compiled(const char* file) {
    std::ifstream input(file, std::ios::binary);
    check(bool(input), "missing stock SDK image");
    const std::vector<std::uint8_t> bytes{std::istreambuf_iterator<char>(input), {}};
    return std::make_shared<const nvr::Image>(nvr::load(bytes));
}

void compiled(char** paths) {
    using Old = ScopedStreamProfileV2;
    using New = ScopedLookupProfileV4;
    const auto v4 = load_compiled(paths[0]), v3 = load_compiled(paths[1]);
    const auto good = New::verify(v4);
    check(v4->imports.size() == 6 && Old::verify_duplex(v3).imports() == 5,
          "wrong stock SDK profile cardinality");
    rejects([&] { (void)New::verify(v3); }, "V4 admitted stock SDK V3");
    rejects([&] { (void)Old::verify_duplex(v4); }, "V3 admitted stock SDK V4");

    const auto raw = [](const nvr::Image& im, std::string_view name) -> const nvr::Import& {
        const auto where = std::ranges::find(im.imports, name, &nvr::Import::name);
        check(where != im.imports.end(), "missing exact compiled lookup import");
        return *where;
    };
    const auto type = [](const nvr::Image& im, std::uint32_t index, nvr::TypeKind kind, unsigned width) {
        return im.types.at(index).kind == kind && im.types.at(index).width == width;
    };
    const std::string_view name = "neura.service.scoped.lookup.read_i64";
    const auto& read = raw(*v4, name);
    const auto index = static_cast<std::size_t>(&read - v4->imports.data());
    using enum nvr::TypeKind;
    check(good.operation(index) == New::Operation::Lookup && read.interface_version == 4 &&
          read.parameter_types.size() == 2 && type(*v4, read.parameter_types[0], Unsigned, 64) &&
          type(*v4, read.parameter_types[1], Unsigned, 64) && type(*v4, read.success_type, Signed, 64) &&
          type(*v4, read.error_type, Unsigned, 32), "wrong compiled scalar Result binding");
    bool used = false;
    for (const auto& f : v4->functions) for (const auto& b : f.blocks) for (const auto& e : b.exits)
        if (e.kind == nvr::ExitKind::Host && e.target == index && e.arguments.size() == 2 &&
            e.result_slot != nvr::absent && e.error_slot != nvr::absent)
            used = true;
    check(used, "lookup SDK import was never called with value and error destinations");

    // These are independently compiled, structurally loadable images, not
    // byte mutations or rejection by a source parser.
    const auto key32 = load_compiled(paths[2]), unsigned_value = load_compiled(paths[3]);
    const auto wrong_name = load_compiled(paths[4]);
    check(type(*key32, raw(*key32,name).parameter_types.at(1), Unsigned, 32), "wrong key negative did not compile");
    check(type(*unsigned_value, raw(*unsigned_value,name).success_type, Unsigned, 64), "wrong result negative did not compile");
    check(raw(*wrong_name,"neura.service.scoped.lookup.read_i64_alt").interface_version == 4, "wrong name negative did not compile");
    for (const auto& denied : {key32,unsigned_value,wrong_name})
        rejects([&] { (void)New::verify(denied); }, "V4 admitted alternate stock SDK signature");
    std::cout << "stock SDK preflight: V4 six imports; V3 and three real alternate signatures rejected\n";
}
}

int main(int argc, char** argv) {
    try {
#ifdef NEURA_PRIVATE_LOOKUP_BRIDGE
        if (argc > 1 && std::string_view(argv[1]) == PreparedMuxProcess::command) {
            if (argc != 6) throw std::invalid_argument("wrong private lookup fixture shape");
            if (std::string_view(argv[5]) == PreparedMuxProcess::lookup_transport_fixture_role)
                return ScopedLookupVmProbe::prepared_child(argc,argv);
            if (std::string_view(argv[5]) == PreparedMuxProcess::lookup_overlap_fixture_role)
                return ScopedLookupVmProbe::overlap_child(argc,argv);
            if (std::string_view(argv[5]) == PreparedMuxProcess::reviewed_lookup_worker_role)
                return neura::server::worker::run_prepared_reviewed_lookup_worker(argc,argv,[](
                        int fd,std::shared_ptr<const neura::nvr::Image> image,std::size_t count)
                        -> std::unique_ptr<neura::server::worker::PreparedScopedFixture> {
                    return std::make_unique<neura::server::PreparedReviewedLookupChild>(fd,std::move(image),count);
                });
            if (std::string_view(argv[5]) == PreparedMuxProcess::reviewed_lookup_abort_role) {
                const auto make=[](int fd,std::shared_ptr<const neura::nvr::Image> image,std::size_t count)
                    -> std::unique_ptr<neura::server::worker::PreparedScopedFixture> {
                    return std::make_unique<neura::server::PreparedReviewedLookupChild>(fd,std::move(image),count,
                        neura::server::reviewed_lookup_wire::Mode::PreReceiveAbort);
                };
                bool old_refused=false, installed_refused=false;
                try { (void)neura::server::worker::run_prepared_mux_worker(argc,argv); }
                catch (const std::invalid_argument&) { installed_refused=true; }
                try { (void)neura::server::worker::run_prepared_reviewed_lookup_worker(argc,argv,make); }
                catch (const std::invalid_argument&) { old_refused=true; }
                if (!old_refused || !installed_refused) throw std::logic_error("non-negotiated path accepted abort role");
                return neura::server::worker::run_prepared_reviewed_lookup_abort(argc,argv,make);
            }
            if (std::string_view(argv[5]) == PreparedMuxProcess::reviewed_lookup_permit_role) {
                const auto make=[](int fd,std::shared_ptr<const neura::nvr::Image> image,std::size_t count)
                    -> std::unique_ptr<neura::server::worker::PreparedScopedFixture> {
                    return std::make_unique<neura::server::PreparedReviewedLookupChild>(fd,std::move(image),count,
                        neura::server::reviewed_lookup_wire::Mode::ControlledPermit);
                };
                const auto refuses=[&](auto run) {
                    try { (void)run(); }
                    catch (const std::invalid_argument&) { return true; }
                    return false;
                };
                if (!refuses([&]{return neura::server::worker::run_prepared_mux_worker(argc,argv);}) ||
                    !refuses([&]{return neura::server::worker::run_prepared_reviewed_lookup_worker(argc,argv,make);}) ||
                    !refuses([&]{return neura::server::worker::run_prepared_reviewed_lookup_abort(argc,argv,make);}))
                    throw std::logic_error("old role accepted the controlled-Permit selector");
                return neura::server::worker::run_prepared_reviewed_lookup_permit(argc,argv,make);
            }
            if (std::string_view(argv[5]) == PreparedMuxProcess::reviewed_lookup_capacity_role) {
                const auto make=[](int fd,std::shared_ptr<const neura::nvr::Image> image,std::size_t count)
                    -> std::unique_ptr<neura::server::worker::PreparedScopedFixture> {
                    return std::make_unique<neura::server::PreparedReviewedLookupChild>(fd,std::move(image),count,
                        neura::server::reviewed_lookup_wire::Mode::EscrowCapacity);
                };
                const auto refuses=[&](auto run) {
                    try { (void)run(); }
                    catch (const std::invalid_argument&) { return true; }
                    return false;
                };
                if (!refuses([&]{return neura::server::worker::run_prepared_mux_worker(argc,argv);}) ||
                    !refuses([&]{return neura::server::worker::run_prepared_reviewed_lookup_worker(argc,argv,make);}) ||
                    !refuses([&]{return neura::server::worker::run_prepared_reviewed_lookup_abort(argc,argv,make);}) ||
                    !refuses([&]{return neura::server::worker::run_prepared_reviewed_lookup_permit(argc,argv,make);}))
                    throw std::logic_error("old role accepted the escrow Capacity selector");
                return neura::server::worker::run_prepared_reviewed_lookup_capacity(argc,argv,make);
            }
            if (std::string_view(argv[5]) == PreparedMuxProcess::reviewed_lookup_renewal_role) {
                const auto make=[](int fd,std::shared_ptr<const neura::nvr::Image> image,std::size_t count)
                    -> std::unique_ptr<neura::server::worker::PreparedScopedFixture> {
                    return std::make_unique<neura::server::PreparedReviewedLookupChild>(fd,std::move(image),count,
                        neura::server::reviewed_lookup_wire::Mode::EscrowRenewal);
                };
                const auto refuses=[&](auto run) {
                    try { (void)run(); }
                    catch (const std::invalid_argument&) { return true; }
                    return false;
                };
                if (!refuses([&]{return neura::server::worker::run_prepared_mux_worker(argc,argv);}) ||
                    !refuses([&]{return neura::server::worker::run_prepared_reviewed_lookup_permit(argc,argv,make);}) ||
                    !refuses([&]{return neura::server::worker::run_prepared_reviewed_lookup_capacity(argc,argv,make);}))
                    throw std::logic_error("old role accepted the escrow Renewal selector");
                return neura::server::worker::run_prepared_reviewed_lookup_renewal(argc,argv,make);
            }
            if (std::string_view(argv[5]) == PreparedMuxProcess::reviewed_lookup_wall_role) {
                const auto make=[](int fd,std::shared_ptr<const neura::nvr::Image> image,std::size_t count)
                    -> std::unique_ptr<neura::server::worker::PreparedScopedFixture> {
                    return std::make_unique<neura::server::PreparedReviewedLookupChild>(fd,std::move(image),count,
                        neura::server::reviewed_lookup_wire::Mode::EscrowWallLease);
                };
                const auto refuses=[&](auto run) {
                    try { (void)run(); }
                    catch (const std::invalid_argument&) { return true; }
                    return false;
                };
                if (!refuses([&]{return neura::server::worker::run_prepared_mux_worker(argc,argv);}) ||
                    !refuses([&]{return neura::server::worker::run_prepared_reviewed_lookup_capacity(argc,argv,make);}) ||
                    !refuses([&]{return neura::server::worker::run_prepared_reviewed_lookup_renewal(argc,argv,make);}))
                    throw std::logic_error("old role accepted the bounded wall selector");
                return neura::server::worker::run_prepared_reviewed_lookup_wall(argc,argv,make);
            }
            throw std::invalid_argument("wrong private lookup fixture role");
        }
        if (argc == 3 && std::string_view(argv[1]) == "--compiled-lookup-reviewed-http-wall") {
            if (!PreparedMuxProcess::spawn_supported()) return 77;
            ScopedLookupVmProbe::reviewed_host_relay(argv[2],true,false,false,false,false,false,false,false,true);
            ScopedLookupVmProbe::reviewed_host_relay(argv[2],true,true,false,false,false,false,false,false,true);
            ScopedLookupVmProbe::reviewed_host_relay(argv[2],true,false,false,false,false,false,false,true,true);
            return 0;
        }
        if (argc == 3 && std::string_view(argv[1]) == "--compiled-lookup-reviewed-http-renewal") {
            if (!PreparedMuxProcess::spawn_supported()) return 77;
            ScopedLookupVmProbe::reviewed_host_relay(argv[2],true,false,false,false,false,false,true);
            ScopedLookupVmProbe::reviewed_host_relay(argv[2],true,true,false,false,false,false,true);
            ScopedLookupVmProbe::reviewed_host_relay(argv[2],true,false,false,false,false,false,true,true);
            return 0;
        }
        if (argc == 3 && std::string_view(argv[1]) == "--compiled-lookup-reviewed-http-host-governance") {
            if (!PreparedMuxProcess::spawn_supported()) return 77;
            ScopedLookupVmProbe::reviewed_host_relay(argv[2],true,false,false,false,false,true,false,false,false,true);
            return 0;
        }
        if (argc == 3 && std::string_view(argv[1]) == "--compiled-lookup-reviewed-http-supervised-debt") {
            if (!PreparedMuxProcess::spawn_supported()) return 77;
            ScopedLookupVmProbe::reviewed_host_relay(argv[2],true,false,false,false,false,true);
            return 0;
        }
        if (argc == 3 && std::string_view(argv[1]) == "--compiled-lookup-reviewed-http-capacity") {
            if (!PreparedMuxProcess::spawn_supported()) return 77;
            ScopedLookupVmProbe::reviewed_host_relay(argv[2],true,false,false,false,true);
            return 0;
        }
        if (argc == 3 && std::string_view(argv[1]) == "--compiled-lookup-reviewed-http-controlled-permit") {
            if (!PreparedMuxProcess::spawn_supported()) return 77;
            ScopedLookupVmProbe::reviewed_host_relay(argv[2],true,false,false,true);
            ScopedLookupVmProbe::reviewed_host_relay(argv[2],true,true,false,true);
            return 0;
        }
        if (argc == 3 && std::string_view(argv[1]) == "--compiled-lookup-reviewed-http-ingress-abort") {
            if (!PreparedMuxProcess::spawn_supported()) return 77;
            ScopedLookupVmProbe::reviewed_host_relay(argv[2],false,false,true);
            return 0;
        }
        if (argc == 3 && std::string_view(argv[1]) == "--compiled-lookup-reviewed-http-assigned-loss") {
            if (!PreparedMuxProcess::spawn_supported()) return 77;
            ScopedLookupVmProbe::reviewed_host_relay(argv[2],true,true);
            return 0;
        }
        if (argc == 3 && std::string_view(argv[1]) == "--compiled-lookup-reviewed-http") {
            if (!PreparedMuxProcess::spawn_supported()) return 77;
            ScopedLookupVmProbe::reviewed_host_relay(argv[2],true);
            return 0;
        }
        if (argc == 3 && std::string_view(argv[1]) == "--compiled-lookup-reviewed-host-relay") {
            if (!PreparedMuxProcess::spawn_supported()) return 77;
            ScopedLookupVmProbe::reviewed_host_relay(argv[2]);
            return 0;
        }
        if (argc == 4 && std::string_view(argv[1]) == "--compiled-lookup-reviewed-prepared") {
            if (!PreparedMuxProcess::spawn_supported()) return 77;
            ScopedLookupVmProbe::reviewed_prepared(argv[2],argv[3]);
            return 0;
        }
        if (argc == 3 && std::string_view(argv[1]) == "--compiled-lookup-reviewed-worker") {
            const auto image=load_compiled(argv[2]);
            neura::server::lookup_prepared_fixture::reviewed_worker_transport(image,false);
            neura::server::lookup_prepared_fixture::reviewed_worker_transport(image,true);
            std::cout << "real compiled V4 App, bounded typed NWM2 queues, both outcomes and fresh route; no prepared process or SQL in this test\n";
            return 0;
        }
        if (argc == 3 && std::string_view(argv[1]) == "--compiled-lookup-v4-escrow") {
            ScopedLookupVmProbe::v4_escrow(load_compiled(argv[2]));
            return 0;
        }
        if (argc == 3 && std::string_view(argv[1]) == "--compiled-lookup-controlled-permit") {
            ScopedLookupVmProbe::controlled_permit(load_compiled(argv[2]));
            return 0;
        }
        if (argc == 3 && std::string_view(argv[1]) == "--compiled-lookup-owned-overlap") {
            ScopedLookupVmProbe::owned_stream_overlap(ScopedLookupProfileV4::verify(load_compiled(argv[2])));
            return 0;
        }
        if (argc == 3 && std::string_view(argv[1]) == "--compiled-lookup-http-reset") {
            if (!PreparedMuxProcess::spawn_supported()) return 77;
            ScopedLookupVmProbe::outer_overlap(argv[2],true,false,true,true);
            return 0;
        }
        if (argc == 3 && std::string_view(argv[1]) == "--compiled-lookup-http-owners") {
            if (!PreparedMuxProcess::spawn_supported()) return 77;
            ScopedLookupVmProbe::outer_overlap(argv[2],false,false,true);
            return 0;
        }
        if (argc == 3 && std::string_view(argv[1]) == "--compiled-lookup-owner-exchange") {
            if (!PreparedMuxProcess::spawn_supported()) return 77;
            ScopedLookupVmProbe::outer_overlap(argv[2],false,true);
            return 0;
        }
        if (argc == 3 && std::string_view(argv[1]) == "--compiled-lookup-outer-cancel") {
            if (!PreparedMuxProcess::spawn_supported()) return 77;
            ScopedLookupVmProbe::outer_overlap(argv[2],true);
            return 0;
        }
        if (argc == 3 && std::string_view(argv[1]) == "--compiled-lookup-outer-overlap") {
            if (!PreparedMuxProcess::spawn_supported()) return 77;
            ScopedLookupVmProbe::outer_overlap(argv[2]);
            return 0;
        }
        if (argc == 5 && std::string_view(argv[1]) == "--compiled-lookup-prepared") {
            if (!PreparedMuxProcess::spawn_supported()) return 77;
            ScopedLookupVmProbe::prepared_transport(argv[2],argv[3],argv[4]);
            return 0;
        }
#endif
        if (argc == 1) { profiles(); envelopes(); }
        else if (argc == 7 && std::string_view(argv[1]) == "--compiled-v4") compiled(argv+2);
        else if (argc == 3 && std::string_view(argv[1]) == "--compiled-vm-receipts") {
            ScopedLookupVmProbe::test(ScopedLookupProfileV4::verify(load_compiled(argv[2])));
            std::cout << "actual SDK App: scoped lookup delivery, cancellation tombstone and stale Return\n";
        }
#ifdef NEURA_PRIVATE_LOOKUP_BRIDGE
        else if (argc == 3 && std::string_view(argv[1]) == "--compiled-lookup-bridge") {
            ScopedLookupVmProbe::wire_bridge(ScopedLookupProfileV4::verify(load_compiled(argv[2])));
        }
#endif
        else throw std::invalid_argument("expected --compiled-v4 or --compiled-vm-receipts with SDK images");
        return 0;
    }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
