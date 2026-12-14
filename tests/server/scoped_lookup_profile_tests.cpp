#include "server/scoped_lookup_profile.hpp"
#include "server/scoped_lookup_wire.hpp"
#include "server/scoped_stream_profile.hpp"

#include <iostream>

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
}

int main() {
    try { profiles(); envelopes(); return 0; }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
