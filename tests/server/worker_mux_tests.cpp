#include "server/worker_mux.hpp"
#include "server/reviewed_scoped_lookup_wire.hpp"
#include "worker_mux_fixture.hpp"

#include <iostream>
#include <stdexcept>

namespace {
using namespace neura;
using namespace server::worker;
using D = Direction;
using K = FrameKind;
using R = MuxResult;
using neura::testing::worker_mux_fixture::assign;

void check(bool success, const char* message) {
    if (!success) throw std::runtime_error(message);
}

struct Wire {
    WorkerMux queue;

    MuxResult send(MuxKey key, D direction, std::uint64_t sequence, K kind, std::span<const std::uint8_t> body = {}) {
        auto bytes = encode_mux({key, direction, sequence, kind, body});
        check(!bytes.empty(), "unencodable test packet");
        return queue.accept(bytes, direction);
    }

    void put(MuxKey key, D direction, std::uint64_t sequence, K kind, std::span<const std::uint8_t> body = {}) {
        check(send(key, direction, sequence, kind, body) == R::Accepted, "complete packet refused");
    }

    bool retire(MuxKey key) { return queue.retire(key); }
    std::optional<Frame> pop(MuxKey key, D direction) { return queue.pop(key, direction); }

    Frame take(MuxKey key, D direction, K kind) {
        auto frame = queue.pop(key, direction);
        check(frame && frame->kind == kind, "per-direction FIFO lost frame");
        return std::move(*frame);
    }
};

void budgets_and_identity() {
    constexpr auto host = D::HostToWorker, worker = D::WorkerToHost;
    // A slow stream is capped independently; aggregate backlog is capped too.
    Wire wire{WorkerMux({2, 250, 340, 2, 3, 1, 4})};
    const MuxKey a{0, 1}, b{1, 1}, next_a{0, 2};
    wire.put(a, host, 0, K::Assign, assign("a", 2));
    wire.put(a, host, 1, K::BodyChunk, std::array<std::uint8_t, 1>{21});
    check(wire.send(a, host, 2, K::BodyChunk, std::array<std::uint8_t, 1>{22}) == R::Backpressure,
          "slow stream exceeded queued frame cap");
    wire.put(b, host, 0, K::Assign, assign("b"));
    check(wire.send(b, host, 1, K::BodyEnd) == R::Backpressure, "aggregate queue unbounded");
    wire.take(a, host, K::Assign);
    wire.put(b, host, 1, K::BodyEnd);
    wire.take(b, host, K::Assign);
    wire.take(b, host, K::BodyEnd);
    check(wire.send(a, host, 3, K::BodyEnd) == R::Protocol, "out of order frame admitted");
    check(wire.send(a, host, 2, K::BodyEnd) == R::Protocol, "truncated body accepted");
    wire.put(a, host, 2, K::BodyChunk, std::array<std::uint8_t, 1>{22});
    check(wire.take(a, host, K::BodyChunk).body == std::vector<std::uint8_t>{21} &&
          wire.take(a, host, K::BodyChunk).body == std::vector<std::uint8_t>{22}, "stream body reversed");
    check(wire.send(a, host, 3, K::BodyChunk, std::array<std::uint8_t, 1>{23}) == R::Protocol,
          "declared body bound exceeded");
    wire.put(a, host, 3, K::BodyEnd);
    wire.take(a, host, K::BodyEnd);
    wire.put(a, host, 4, K::Cancel);
    wire.take(a, host, K::Cancel);
    check(!wire.queue.retire(a) && wire.send(next_a, host, 0, K::Assign, assign("next")) == R::Protocol,
          "advisory cancel freed a live slot");
    wire.put(a, worker, 0, K::Head, encode_head({200, {}, 0}));
    wire.put(a, worker, 1, K::BodyEnd);
    wire.take(a, worker, K::Head);
    wire.put(a, worker, 2, K::Done);
    check(!wire.queue.retire(a), "retirement discarded queued terminal frames");
    wire.take(a, worker, K::BodyEnd);
    wire.take(a, worker, K::Done);
    check(wire.queue.retire(a), "terminal stream could not retire");
    wire.put(next_a, host, 0, K::Assign, assign("next"));
    check(wire.send(a, host, 5, K::Cancel) == R::Stale && !wire.queue.pop(a, host),
          "old generation routed into new stream");

    auto truncated = encode_mux({b, worker, 0, K::Head, encode_head({200, {}, 0})});
    truncated.pop_back();
    check(wire.queue.accept(truncated, worker) == R::Protocol, "truncated inner frame accepted");
    auto marked = encode_mux({b, worker, 0, K::Head, encode_head({200, {}, 0})});
    check(wire.queue.accept(marked, host) == R::Protocol, "wire direction was not checked");
    check(wire.queue.accept(std::span(marked).subspan(mux_prefix), worker) == R::Protocol,
          "identityless legacy frame admitted into mux");
    wire.put(b, worker, 0, K::Head, encode_head({200, {}, 0}));
}

void byte_credits_and_crossed_cancel() {
    constexpr auto host = D::HostToWorker, worker = D::WorkerToHost;
    constexpr MuxKey a{0, 1}, b{1, 1};
    const auto head = assign("a", -1);
    const auto room = mux_prefix + 2 * frame_header_bytes + head.size() + mux_prefix;
    const std::array<std::uint8_t, 8> chunk{};
    // Exact accounting includes framing overhead; no retry burns sequence.
    Wire bounded{WorkerMux({2, room, room, 10, 20, 2, 64})};
    bounded.put(a, host, 0, K::Assign, head);
    check(bounded.send(a, host, 1, K::BodyChunk, chunk) == R::Backpressure, "stream bytes exceeded cap");
    check(bounded.send(b, host, 0, K::Assign, head) == R::Backpressure, "channel bytes exceeded cap");
    bounded.take(a, host, K::Assign);
    bounded.put(a, host, 1, K::BodyChunk, chunk);
    check(bounded.take(a, host, K::BodyChunk).body.size() == chunk.size(), "retry lost body");
    bounded.put(b, host, 0, K::Assign, head);

    // Mirrors the two endpoint orders. The host sent Cancel without yet
    // receiving Done; the worker had already finished, so ignores it.
    const MuxLimits limits{1, 1024, 1024, 16, 16, 2, 64};
    Wire left{WorkerMux(limits)}, right{WorkerMux(limits)};
    for (auto* peer : {&left, &right}) {
        peer->put(a, host, 0, K::Assign, assign("a"));
        peer->put(a, host, 1, K::BodyEnd);
        peer->take(a, host, K::Assign);
        peer->take(a, host, K::BodyEnd);
    }
    right.put(a, worker, 0, K::Head, encode_head({200, {}, 0}));
    right.put(a, worker, 1, K::BodyEnd);
    right.put(a, worker, 2, K::Done);
    left.put(a, host, 2, K::Cancel);
    check(right.send(a, host, 2, K::Cancel) == R::Stale, "crossed terminal cancel reopened worker state");
    for (std::uint64_t sequence = 0; sequence < 3; ++sequence) {
        const auto kind = sequence == 0 ? K::Head : sequence == 1 ? K::BodyEnd : K::Done;
        const auto frame = right.take(a, worker, kind);
        left.put(a, worker, sequence, frame.kind, frame.body);
        left.take(a, worker, kind);
    }
    left.take(a, host, K::Cancel);
    check(left.queue.retire(a) && right.queue.retire(a), "crossed cancel blocked deterministic retirement");
}

#ifdef __linux__
void reviewed_lookup_transport_contract() {
    namespace v4 = neura::server::reviewed_lookup_wire;
    namespace srv = neura::server;
    using L = v4::Lease;
    using namespace std::chrono_literals;
    constexpr auto host=D::HostToWorker, worker=D::WorkerToHost;
    constexpr MuxKey a{0,1},b{1,1},next{0,2},later{0,3};
    const auto now=v4::Clock::now(), due=now+1500ms;
    constexpr std::size_t max_input=v4::credit::body_limit;
    const std::array<std::uint8_t,1> byte{'x'};
    const std::string media(v4::stream::media);

    Wire wire{WorkerMux({2,2048,4096,1,2,1,256})};
    v4::Routes state;
    struct Seq { std::uint64_t host=1,worker=0; };
    std::array<Seq,2> counters{};
    auto start=[&](MuxKey key,std::size_t bytes) {
        // This fixture models the post-authenticated Assign handoff; trust
        // and deadline bank verification belong to the future adapter.
        wire.put(key,host,0,K::Assign,assign("reviewed",-1));
        wire.take(key,host,K::Assign);
        check(state.begin(key,due,bytes,now),"authorized route setup failed");
        counters[key.slot]={};
    };
    auto try_frame=[&](MuxKey key,D dir,K kind,std::span<const std::uint8_t> body={},bool take=true,
                       std::optional<v4::Clock::time_point> sample={}) {
        auto& counter=dir==host?counters[key.slot].host:counters[key.slot].worker;
        const auto original=state.snapshot(key);
        const auto packet=MuxPacket{key,dir,counter,kind,body};
        const auto accepted=state.enqueue(packet,sample.value_or(now),[&](const auto& p) {
            return wire.send(p.key,p.direction,p.sequence,p.kind,p.body)==R::Accepted;
        });
        if (accepted) {
            ++counter;
            if (take) (void)wire.take(key,dir,kind);
        } else check(state.snapshot(key)==original,"failed frame advanced route state");
        return accepted;
    };
    auto put=[&](MuxKey key,D dir,K kind,std::span<const std::uint8_t> body={},bool take=true) {
        check(try_frame(key,dir,kind,body,take),"valid reviewed V4 frame refused");
    };
    auto supply=[&](MuxKey key,std::uint32_t call,std::size_t offset,std::size_t total) {
        const auto credit=v4::credit::CreditWindow::next(call-1,offset,total);
        check(credit.has_value(),"fixture invalid next credit");
        const auto bytes=v4::credit::encode_credit(*credit);
        put(key,worker,K::Call,bytes);
        put(key,host,K::Return,bytes);
        put(key,host,K::BodyChunk,byte);
    };

    check(!state.begin({0,2},due,1,now) && !state.begin({2,1},due,1,now) &&
          !state.begin(a,now,1,now) && !state.begin(a,due,257,now),"invalid first route admission accepted");
    start(a,max_input);
    start(b,1);
    check(!state.begin(next,due+1s,1,now) && !try_frame(a,host,K::BodyEnd) &&
          !try_frame(a,host,K::BodyChunk,byte),"incomplete or uncredited body was accepted");

    const auto first=v4::credit::encode_credit({1,0,64});
    check(!try_frame(a,worker,K::Call,v4::credit::encode_credit({2,0,64})) &&
          !try_frame(a,worker,K::Call,v4::credit::encode_credit({1,1,64})) &&
          !try_frame(a,host,K::Call,first),"malformed direction/Call/range was accepted");
    put(a,worker,K::Call,first,false);
    check(!try_frame(a,host,K::Return,first),"actual full NWM2 queue did not backpressure");
    check(state.snapshot(a)->last_call==1 && state.snapshot(a)->waiting && state.snapshot(a)->body_bytes==0,
          "backpressure lost the exact pending credit");
    wire.take(a,worker,K::Call);
    put(a,host,K::Return,first);
    const std::array<std::uint8_t,65> overflow{};
    check(!try_frame(a,host,K::BodyChunk,overflow),"uncredited extra incoming byte accepted");
    put(a,host,K::BodyChunk,byte);
    for (std::uint32_t i=1;i<max_input;++i) supply(a,i+1,i,max_input);
    check(state.snapshot(b)->last_call==0 && state.snapshot(b)->body_bytes==0,"unrelated lane modified");

    put(a,host,K::BodyEnd);
    const v4::lookup::Identity admission{257,1,17,4,23,29,0};
    check(!try_frame(a,worker,K::Call,v4::stream::encode_admission({257,{17,4,1},{23,29}})),
          "reviewed V4 accepted a V3 admission marker");
    const auto marker=v4::encode_admission(admission);
    put(a,worker,K::Call,marker);
    auto changed=admission; ++changed.scope;
    check(!try_frame(a,host,K::Return,v4::encode_admission(changed)),"inexact App admission echo accepted");
    put(a,host,K::Return,marker);

    auto query=admission;
    query.call=258; query.sequence=1;
    put(a,worker,K::Call,v4::lookup::encode(v4::lookup::Call{query,7}));
    check(!try_frame(a,host,K::Return,v4::lookup::encode(v4::lookup::Reply{query,std::int64_t{-42}}),true,due),
          "expired route accepted a productive lookup return");
    put(a,host,K::Return,v4::lookup::encode(v4::lookup::Reply{query,std::int64_t{-42}}));
    ++query.call; ++query.sequence;
    check(!try_frame(a,worker,K::Call,v4::lookup::encode(v4::lookup::Call{query,7})),
          "one-input route accepted a duplicate lookup");
    put(a,worker,K::Head,encode_head({200,{{"Content-Type",media}},-1}));
    auto writer=[&](std::uint32_t call,std::uint64_t sequence,L::Kind kind) {
        const v4::stream::Message m{call,{{17,4,1},{23,29},sequence,kind},true};
        const auto encoded=v4::stream::encode(m);
        if (call==v4::call_limit) check(!v4::stream::decode(encoded,true),"V3 accepted reviewed V4 Call 264");
        if (kind==L::Kind::Open) {
            auto wrong=m; ++wrong.receipt.scope.scope;
            check(!try_frame(a,worker,K::Call,v4::stream::encode(wrong)),"wrong-scope writer Call accepted");
        }
        put(a,worker,K::Call,encoded);
        put(a,host,K::Return,encoded);
    };
    writer(259,2,L::Kind::Open);
    std::array<std::uint8_t,64> text;
    text.fill('a');
    for (std::uint32_t call=260;call<264;++call) {
        put(a,worker,K::BodyChunk,text);
        writer(call,call-257,L::Kind::Chunk);
    }
    check(!try_frame(a,worker,K::BodyChunk,byte),"reviewed response exceeded chunk or byte cap");
    put(a,worker,K::BodyEnd);
    const auto beyond=v4::stream::encode({265,{{17,4,1},{23,29},7,L::Kind::Finish},true});
    check(!try_frame(a,worker,K::Call,beyond),"reviewed V4 exceeded Call 264");
    writer(264,7,L::Kind::Finish);
    put(a,worker,K::Done,{},false);
    const auto retire=[&](MuxKey exact) { return wire.retire(exact); };
    check(!state.retire(a,retire) && !state.begin(next,due,1,now),"queued Done was mistaken for observed retirement");
    wire.take(a,worker,K::Done);
    check(state.snapshot(a)->last_call==264 && state.snapshot(a)->response_bytes==256 && state.retire(a,retire) &&
          !state.snapshot(a),"completed wire did not retire exact generation");
    start(next,1);
    check(!try_frame(a,host,K::Return,first) && !try_frame(a,worker,K::Done),"retired route affected replacement");
    supply(next,1,0,1);
    put(next,host,K::BodyEnd);
    const v4::lookup::Identity m2{2,0,17,5,31,37,10};
    put(next,worker,K::Call,v4::encode_admission(m2));
    put(next,host,K::Return,v4::encode_admission(m2));
    auto pending=m2; pending.call=3; pending.sequence=11;
    put(next,worker,K::Call,v4::lookup::encode(v4::lookup::Call{pending,7}));
    put(next,host,K::Cancel);
    check(!state.retire(next,retire) && !try_frame(next,worker,K::Done) &&
          !try_frame(next,host,K::Return,v4::lookup::encode(v4::lookup::Reply{pending,std::int64_t{-42}})),
          "Cancel released a live tombstone or published a late physical value");
    put(next,host,K::Return,v4::lookup::encode(v4::lookup::Reply{pending,v4::lookup::Error::Cancelled}));
    put(next,worker,K::Head,encode_head({503,{},0}));
    put(next,worker,K::BodyEnd);
    put(next,worker,K::Done);
    check(state.retire(next,retire) && !state.snapshot(next),"cancelled exact route did not retire");
    start(later,1);
    const auto late=v4::lookup::encode(v4::lookup::Reply{pending,v4::lookup::Error::Cancelled});
    check(!try_frame(next,host,K::Return,late) && !try_frame(later,host,K::Return,late) &&
          state.snapshot(later)->last_call==0 && state.snapshot(later)->original_deadline==due &&
          state.snapshot(b)->last_call==0,"old Return, deadline or accounting leaked into fresh generation");
    check(!try_frame(later,worker,K::Call,v4::credit::encode_credit({1,0,1}),true,due),
          "expired later route generated new byte credit");
    const auto outstanding=v4::credit::encode_credit({1,0,1});
    put(later,worker,K::Call,outstanding);
    check(try_frame(later,host,K::Cancel,{},true,due) &&
          !try_frame(later,host,K::BodyEnd,{},true,due) &&
          try_frame(later,host,K::Return,outstanding,true,due) &&
          !try_frame(later,host,K::BodyChunk,byte,true,due) &&
          try_frame(later,host,K::BodyEnd,{},true,due),
          "cancelled upload failed exact late credit unwind or regained byte authority");
    put(later,worker,K::Head,encode_head({504,{},0}));
    put(later,worker,K::BodyEnd);
    put(later,worker,K::Done);
    check(state.retire(later,retire),"expired upload wire generation did not retire");

    v4::Routes receiver;
    check(receiver.begin(a,due,1,now) &&
          receiver.observe({a,worker,0,K::Call,outstanding},now) &&
          !receiver.observe({a,worker,1,K::Call,outstanding},now) &&
          receiver.snapshot(a)->last_call==1,
          "inbound typed observation advanced a duplicate");
    std::cout << "reviewed V4: bounded typed route, dynamic 264 Call ledger and exact NWM2 retirement; no live App\n";
}
#endif

} // namespace

int main() {
    try {
        budgets_and_identity();
        byte_credits_and_crossed_cancel();
#ifdef __linux__
        reviewed_lookup_transport_contract();
#endif
        Wire wire{WorkerMux({2, 1024, 2048, 16, 32, 1, 16})};
        neura::testing::worker_mux_fixture::interleaved_execution_wires(wire);
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << "\n";
        return 1;
    }
    std::cout << "multiplexed worker codec checks passed\n";
}
