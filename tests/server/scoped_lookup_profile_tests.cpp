#ifdef NEURA_PRIVATE_LOOKUP_BRIDGE
#include "server/private_lookup_relay.hpp"
#include "server/scoped_lookup_child_bridge.hpp"
#include "util/sha256.hpp"
#include <sqlite3.h>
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
    static nvm::HostCompletion load(nvm::HostValue input) {
        auto actual = read_catalog(std::move(input));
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
    static void release() { release_ = true; }
    static Owner open(std::string bytes) {
        read_ = release_ = false;
        const auto pin = util::sha256_hex(bytes);
        return Owner(1, std::move(bytes), pin, load);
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
