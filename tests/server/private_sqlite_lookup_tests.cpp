#include "server/private_lookup_relay.hpp"
#include "server/reviewed_lookup_host_leg.hpp"
#include "util/sha256.hpp"

#include <sqlite3.h>

#include <atomic>
#include <iostream>
#include <memory>
#include <poll.h>

namespace neura::server::private_lookup {
namespace {
using namespace std::chrono_literals;
std::atomic<bool> read_done, release;

void require(bool good, const char* message) {
    if (!good) throw std::runtime_error(message);
}
template<class Condition> bool await(Condition predicate) {
    const auto until = Owner::Clock::now() + 2s;
    for (;;) {
        if (predicate()) return true;
        if (Owner::Clock::now() >= until) return false;
        std::this_thread::sleep_for(1ms);
    }
}
bool read_physical(const nvm::ReactorWakeup::Watch& watch,int ms) {
    pollfd descriptor{watch.descriptor(),POLLIN,0};
    const auto result=::poll(&descriptor,1,ms);
    require(result>=0,"private lookup physical fd poll failed");
    return result==1 && (descriptor.revents&POLLIN);
}
struct Release {
    ~Release() { release = true; }
};

std::string catalog(const char* schema) {
    sqlite3* db = nullptr;
    const int opened = sqlite3_open(":memory:", &db);
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> held(db, sqlite3_close);
    require(opened == SQLITE_OK && sqlite3_exec(db, schema, nullptr, nullptr, nullptr) == SQLITE_OK,
            "SQLite fixture create failed");
    sqlite3_int64 size = 0;
    std::unique_ptr<unsigned char, decltype(&sqlite3_free)> bytes(sqlite3_serialize(db, "main", &size, 0), sqlite3_free);
    require(bytes && size > 0 && size <= static_cast<sqlite3_int64>(catalog_limit), "bad SQLite fixture image");
    return {reinterpret_cast<const char*>(bytes.get()), static_cast<std::size_t>(size)};
}
}

class OwnerProbe {
public:
    static Owner staged(const std::string& bytes) { return {1, bytes, util::sha256_hex(bytes), held_read}; }
private:
    static nvm::HostCompletion held_read(nvm::HostValue value) {
        auto answer = read_catalog(std::move(value)); // Real SQLite completes before late publishing.
        read_done = true;
        if (!await([] { return release.load(); })) throw std::runtime_error("fixture hold timed out");
        return answer;
    }
};


void relay_checks(const std::string& bytes) {
    using mux = Relay;
    using Clock = mux::Clock;
    namespace wire = scoped_lookup_wire;
    using worker::Direction;
    using worker::FrameKind;
    using worker::MuxKey;

    read_done = release = false;
    auto owner = OwnerProbe::staged(bytes);
    Release unwind;
    Relay relay(owner);
    const auto physical=relay.physical_watch();
    const MuxKey old{0, 1}, peer{1, 1}, successor{0, 2};
    const wire::Identity first{3, 1, 20, 40, 60, 80, 100};
    const wire::Identity other{3, 0, 20, 41, 61, 81, 101};
    const wire::Identity fresh{3, 1, 20, 42, 62, 82, 102};
    const auto original = Clock::now() + 1800ms;

    auto accept = [&](MuxKey route, wire::Identity id, std::uint64_t process = 1, bool wrong_scope = false) {
        const auto encoded = wire::encode(wire::Call{id, 7});
        const wire::Admission admitted{route,id.call,id.slot,id.domain,id.generation,id.task,
                                        id.scope + (wrong_scope ? 1u : 0u),id.sequence-1};
        return relay.accept({route,Direction::WorkerToHost,4,FrameKind::Call,encoded}, admitted, process, original);
    };
    require(accept(old, first, 2) == mux::Intake::Invalid &&
            accept(old, first, 1, true) == mux::Intake::Invalid, "unmatched authenticated authority admitted");
    require(accept(old, first) == mux::Intake::Staged && await([] { return read_done.load(); }) &&
            accept(old, first) == mux::Intake::Invalid, "did not stage exactly one real lookup");
    std::vector<std::uint8_t> pending;
    const auto backpressure = [&](MuxKey, std::span<const std::uint8_t> value) {
        pending.assign(value.begin(), value.end());
        return mux::Send::Backpressure;
    };
    const auto queued = [&](MuxKey, std::span<const std::uint8_t> value) {
        pending.assign(value.begin(), value.end());
        return mux::Send::Queued;
    };
    auto answer = [&](MuxKey route, wire::Identity id) {
        return wire::decode_reply({route,Direction::HostToWorker,5,FrameKind::Return,pending},route,id);
    };
    require(relay.flush(old, backpressure) == mux::Flush::Pending && pending.empty(), "live query emitted early result");
    auto stale = first; ++stale.sequence;
    require(!relay.revoke(old, stale) && relay.revoke(old, first) &&
            relay.flush(old, backpressure) == mux::Flush::Backpressure && relay.physical_debt(),
            "revocation lost wire tombstone or repaid physical debt");
    const auto revoked = pending;
    require(!answer(old, stale) && relay.flush(old, queued) == mux::Flush::Queued && pending == revoked &&
            answer(old,first) && std::get<wire::Error>(answer(old,first)->result)==wire::Error::Cancelled &&
            relay.flush(old, queued) == mux::Flush::Empty && accept(old, first) == mux::Intake::Invalid,
            "cancelled Return did not survive backpressure exactly once");

    require(accept(peer,other) == mux::Intake::Refused && relay.flush(peer,queued) == mux::Flush::Queued &&
            answer(peer,other) && std::get<wire::Error>(answer(peer,other)->result)==wire::Error::Busy &&
            relay.physical_debt(), "wire retirement lent retained SQLite job to peer");
    require(!read_physical(physical,0),"early Cancel/Busy Return signalled physical readiness");
    release = true;
    require(read_physical(physical,1000) &&
            relay.take_physical_ready()==Route{1,old.generation,first.task,first.scope,first.sequence,old.slot} &&
            !relay.take_physical_ready() && !relay.physical_debt() && !read_physical(physical,0),
            "cancelled SQLite ticket did not publish the independent exact physical wake");
    require(accept(successor,fresh) == mux::Intake::Staged && !relay.revoke(old,first),
            "fresh route refused or stale cancellation reached replacement");
    require(await([&] { return relay.flush(successor,backpressure) == mux::Flush::Backpressure; }),
            "fresh SQLite scalar never queued to mailbox");
    const auto captured = pending;
    require(!answer(successor,first) && answer(successor,fresh) &&
            std::get<std::int64_t>(answer(successor,fresh)->result)==-42 &&
            relay.flush(successor,queued)==mux::Flush::Queued && captured==pending,
            "late/stale response overrode new result or backpressure lost result");

    const MuxKey cached{0,3};
    auto ready = fresh; ++ready.generation; ++ready.sequence;
    require(accept(cached,ready)==mux::Intake::Staged &&
            await([&] { return relay.flush(cached,backpressure)==mux::Flush::Backpressure; }) &&
            relay.revoke(cached,ready) && relay.flush(cached,queued)==mux::Flush::Queued &&
            answer(cached,ready) && std::get<wire::Error>(answer(cached,ready)->result)==wire::Error::Cancelled,
            "cancel did not suppress an already-ready but uncommitted value");

    read_done = release = false;
    const MuxKey last{0,4};
    auto final = ready; ++final.generation; ++final.sequence;
    require(accept(last,final)==mux::Intake::Staged && await([] { return read_done.load(); }),
            "did not stage final SQLite lookup");
    relay.disconnect();
    require(relay.physical_debt() && relay.flush(last,queued)==mux::Flush::Empty &&
            accept({0,5},final)==mux::Intake::Invalid, "dead caller kept a reply or freed active physical debt");
    require(!read_physical(physical,0),"dead wire signalled unreturned physical SQLite work");
    release = true;
    require(read_physical(physical,1000) &&
            relay.take_physical_ready()==Route{1,last.generation,final.task,final.scope,final.sequence,last.slot} &&
            !relay.physical_debt() && !read_physical(physical,0),
            "dead caller lost the relay's exact physical SQLite wake");
}


void reviewed_host_lookup(const std::string& bytes,std::uint64_t lookup_key,bool explicit_cancel,bool expire_cached) {
    namespace v4=reviewed_lookup_wire;
    using Host=ReviewedLookupHostLeg;
    using D=worker::Direction;
    using F=worker::FrameKind;
    using M=worker::MuxResult;
    using O=Host::Pump;
    using Clock=Host::Clock;
    constexpr worker::MuxKey route{0,1};
    constexpr std::uint64_t process=71;
    constexpr auto incoming=D::WorkerToHost, outgoing=D::HostToWorker;
    const auto original=Clock::now()+(expire_cached?500ms:1500ms);
    v4::Routes routes;
    worker::WorkerMux queue({1,1280,1280,1,1,1,256});
    Host leg(routes,process,bytes,util::sha256_hex(bytes));
    const auto watch=leg.physical_watch();
    std::uint64_t host_seq=0, child_seq=0;
    std::optional<F> attempted;
    auto sink=[&](const worker::MuxPacket& packet) {
        attempted=packet.kind;
        return queue.accept(worker::encode_mux(packet),packet.direction);
    };
    auto take=[&](D direction,F kind) {
        auto frame=queue.pop(route,direction);
        require(frame && frame->kind==kind,"reviewed host leg lost ordering in actual NWM2 queue");
        return std::move(frame->body);
    };
    auto push=[&](D dir,F kind,std::span<const std::uint8_t> payload={},bool hold=false) {
        auto& seq=dir==outgoing?host_seq:child_seq;
        const worker::MuxPacket p{route,dir,seq,kind,payload};
        if (kind==F::Assign) require(sink(p)==M::Accepted,"reviewed host fixture Assign failed");
        else require(routes.enqueue(p,Clock::now(),[&](const auto& q){return sink(q)==M::Accepted;}),
                     "reviewed host fixture phase refused");
        ++seq;
        if (!hold) (void)take(dir,kind);
    };
    nvm::ServerRequest request;
    request.kind=nvm::ServerRequest::request; request.method="POST"; request.target="/typed-test";
    request.body_length=-1;
    push(outgoing,F::Assign,worker::encode_assign(request));
    require(routes.begin(route,original,1,Clock::now()),"reviewed host route did not bind original deadline");
    const auto credit=v4::credit::encode_credit({1,0,1});
    push(incoming,F::Call,credit);
    push(outgoing,F::Return,credit);
    const std::array<std::uint8_t,1> byte{97};
    push(outgoing,F::BodyChunk,byte);
    push(outgoing,F::BodyEnd);
    const v4::lookup::Identity admitted{2,0,83,12,97,101,0};
    const auto marker=v4::encode_admission(admitted);
    push(incoming,F::Call,marker);
    push(outgoing,F::Return,marker);
    auto id=admitted; id.call=3; id.sequence=1;
    const auto call=v4::lookup::encode(v4::lookup::Call{id,lookup_key});
    const auto changed=v4::lookup::encode(v4::lookup::Call{id,lookup_key+1});
    push(incoming,F::Call,call,true); // Keep the real one-frame queue full.
    const auto prior=child_seq-1;
    require(leg.accept({route,incoming,prior,F::Call,changed})==Host::Intake::Invalid &&
            leg.accept({route,incoming,prior,F::Call,call})==Host::Intake::Staged &&
            leg.accept({route,incoming,prior,F::Call,call})==Host::Intake::Invalid,
            "host leg admitted wrong lookup key or duplicate authority");
    auto wrong=id; ++wrong.scope;
    require(!leg.request_cancel(route,wrong),"wrong App origin cancelled a real SQLite route");
    require(read_physical(watch,1000) && leg.take_physical_ready()==
                Route{process,route.generation,id.task,id.scope,id.sequence,route.slot} && !leg.take_physical_ready(),
            "true pinned Owner did not publish the exact independent wake");
    const auto before=host_seq;
    if (explicit_cancel) require(leg.request_cancel(route,id),"exact pre-Return provider cancellation refused");
    const auto first=leg.pump(route,host_seq,sink);
    require(first==O::Backpressure && attempted==(explicit_cancel?F::Cancel:F::Return) && host_seq==before,
            "real NWM2 backpressure advanced a reviewed host Return/Cancel");

    if (expire_cached) {
        std::this_thread::sleep_until(original);
        require(leg.pump(route,host_seq,sink)==O::Backpressure && attempted==F::Cancel && host_seq==before,
                "expiry of cached uncommitted value failed to switch to Cancel first");
    }
    (void)take(incoming,F::Call);
    const bool cancelled=explicit_cancel || expire_cached;
    if (cancelled) {
        require(leg.pump(route,host_seq,sink)==O::CancelQueued && host_seq==before+1 &&
                leg.pump(route,host_seq,sink)==O::Backpressure && host_seq==before+1 && attempted==F::Return,
                "typed cancelled Return passed the actual NWM2 Cancel queue");
        require(take(outgoing,F::Cancel).empty(),"reviewed host Cancel unexpectedly carried a payload");
    }
    require(leg.pump(route,host_seq,sink)==O::ReturnQueued && host_seq==before+(cancelled?2u:1u),
            "reviewed typed Return failed to queue exactly once");
    const auto payload=take(outgoing,F::Return);
    const auto answer=v4::lookup::decode_reply({route,outgoing,host_seq-1,F::Return,payload},route,id);
    const auto expected=cancelled?v4::lookup::Result{v4::lookup::Error::Cancelled}:
        lookup_key==7?v4::lookup::Result{std::int64_t{-42}}:v4::lookup::Result{v4::lookup::Error::NotFound};
    require(answer && answer->result==expected && !routes.lookup_custody(route) &&
            !leg.request_cancel(route,id) && leg.pump(route,host_seq,sink)==O::Idle &&
            !leg.physical_debt(),"reviewed real lookup lost result, accepted a crossed/stale cancellation, or retained debt");
    leg.disconnect();
}

void verify() {
    const auto bytes = catalog("CREATE TABLE catalog(key INTEGER PRIMARY KEY,value INTEGER NOT NULL);"
                               "INSERT INTO catalog VALUES(7,-42)");
    relay_checks(bytes);
    reviewed_host_lookup(bytes,7,false,false);
    reviewed_host_lookup(bytes,8,false,false);
    reviewed_host_lookup(bytes,7,true,false);
    reviewed_host_lookup(bytes,7,false,true);
    const auto pin = util::sha256_hex(bytes);
    bool refused = false;
    try { Owner other(1, bytes, std::string(64, '0')); }
    catch (const std::invalid_argument&) { refused = true; }
    require(refused, "wrong immutable catalog pin was accepted");

    using Clock = Owner::Clock;
    Owner live(1, bytes, pin);
    const auto live_watch=live.physical_watch();
    const Route first{1, 1, 10, 20, 0, 0};
    auto verify_result = [&](Route id, unsigned key, bool success, std::uint64_t bits) {
        require(live.submit(id, key, Clock::now() + 1s) == Admission::Accepted, "lookup refused");
        require(read_physical(live_watch,1000) && live.take_physical_ready()==id && !live.take_physical_ready() &&
                !read_physical(live_watch,0),"real pinned SQLite did not wake its exact successive route");
        const auto got=live.take(id);
        require(got && got->success==success && got->value.bits==bits && !live.take(id),
                "incorrect/duplicate logical result after physical readiness");
    };
    verify_result(first, 7, true, static_cast<std::uint64_t>(-42));
    verify_result({1, 2, 10, 20, 1, 0}, 8, false, static_cast<std::uint64_t>(Miss::NotFound));
    require(live.submit(first, 7, Clock::now() + 1s) == Admission::Invalid, "retired generation recycled");
    require(live.submit({2, 90, 10, 20, 0, 0}, 7, Clock::now() + 1s) == Admission::Invalid, "wrong process admitted");
    require(live.submit({1, 3, 10, 20, 0, 0}, 7, Clock::now()) == Admission::Expired, "past deadline admitted");
    live.close();
    require(live.submit({1, 4, 10, 20, 0, 0}, 7, Clock::now() + 1s) == Admission::Closed, "closed owner admitted");

    for (const bool expire : {false, true}) {
        read_done = release = false;
        auto held = OwnerProbe::staged(bytes);
        const auto held_watch=held.physical_watch();
        Release unwind;
        const auto deadline = Clock::now() + (expire ? 350ms : 1600ms);
        require(held.submit(first, 7, deadline) == Admission::Accepted && await([] { return read_done.load(); }),
                "did not reach actual SQLite post-read barrier");
        require(!held.cancel({1, 1, 10, 21, 0, 0}) && !held.take({1, 1, 10, 20, 1, 0}),
                "wrong scope or sequence used current ownership");
        if (expire) std::this_thread::sleep_until(deadline);
        else require(held.cancel(first), "exact cancellation refused");
        require(!held.take(first) && held.occupied(), "logical retirement repaid physical debt");
        const Route peer{1, 1, 11, 22, 0, 1};
        require(held.submit(peer, 7, Clock::now() + 1s) == Admission::Busy, "late job lent provider capacity");
        require(!read_physical(held_watch,0),"logical cancellation or expiry freed native SQLite capacity");
        release = true;
        require(read_physical(held_watch,1000) && held.take_physical_ready()==first &&
                !held.occupied() && !held.take(first) && !read_physical(held_watch,0),
                "held/expired physical ticket did not wake and retire exactly once");
        require(held.submit(peer, 7, Clock::now() + 1s) == Admission::Invalid, "refused incarnation reused");
        const Route next{1, 2, 11, 22, 0, 1};
        require(held.submit(next, 7, Clock::now() + 1s) == Admission::Accepted, "new owner could not recover capacity");
        std::optional<nvm::HostCompletion> got;
        require(await([&] { return (got = held.take(next)).has_value(); }) &&
                got->success && got->value.bits == static_cast<std::uint64_t>(-42) && !held.occupied(),
                "replacement received no fresh authoritative value");
    }
    std::cout << "private pinned SQLite lookup: exact scalar/miss, cancelled and expired physical debt, fresh successor\n";
}
} // namespace neura::server::private_lookup

int main() {
    try {
        neura::server::private_lookup::verify();
        return 0;
    } catch (const std::exception& failure) {
        std::cerr << failure.what() << '\n';
        return 1;
    }
}
