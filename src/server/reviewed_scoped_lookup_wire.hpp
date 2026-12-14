#pragma once

#ifdef __linux__
#include "server/scoped_ingress_credit.hpp"
#include "server/scoped_lookup_wire.hpp"
#include "server/scoped_stream_wire.hpp"

namespace neura::server::reviewed_lookup_wire {

// Explicit private V4 wire contract. No role is launched by this ledger.
// NWM2 authenticates direction/key/frame sequence independently; the reviewed
// adapter is responsible for that authority, anchor conversion, and physical
// writer/provider settlement before it submits each typed operation here.
namespace stream = scoped_stream_wire;
namespace lookup = scoped_lookup_wire;
namespace credit = worker::bounded_ingress;
using Lease = ScopedStreamLease;
using Clock = Lease::Clock;
using worker::Direction;
using worker::FrameKind;
using worker::MuxKey;
using worker::MuxPacket;

inline constexpr std::uint32_t version = 4;
inline constexpr std::uint32_t admission_code = 0x4e535603;
inline constexpr std::size_t admission_bytes = 52;
inline constexpr std::uint32_t call_limit = credit::body_limit + Lease::chunks_limit + 4;
static_assert(call_limit == 264);

inline std::optional<lookup::Identity> admission(std::span<const std::uint8_t> bytes) {
    if (bytes.size() != admission_bytes || worker::mux::read_le(bytes.subspan(4,4)) != admission_code) return {};
    const auto id=lookup::identity(bytes.first<admission_bytes>());
    // A settled first Receive can have sequence zero; the next VM operation
    // must be strictly newer. Scope/key identity components cannot be zero.
    if (!id.call || id.slot >= stream::lanes || !id.domain || !id.generation || !id.task || !id.scope) return {};
    return id;
}

inline std::vector<std::uint8_t> encode_admission(const lookup::Identity& id) {
    return lookup::prefix(id,admission_code,admission_bytes);
}

// The first word is the existing NWM2 Call/Return ID. This namespace has
// independent discriminators and never treats a Response Head as authority.
enum class PermitKind : std::uint32_t {
    Marker=0x4e505601, Grant, Abort, Settled, Ack,
};
struct PermitMessage {
    PermitKind kind;
    lookup::Identity permit;
    std::uint32_t marker_call;
    std::uint64_t nonce,receive_sequence;
    MuxKey outer;
    bool operator==(const PermitMessage&) const = default;
};
inline constexpr std::size_t permit_bytes=84;
inline constexpr auto abort_envelope_status=204;
inline std::optional<PermitMessage> decode_permit(std::span<const std::uint8_t> bytes) {
    if (bytes.size()!=permit_bytes) return {};
    const auto part=[&](std::size_t at,std::size_t size){return worker::mux::read_le(bytes.subspan(at,size));};
    const auto kind=static_cast<PermitKind>(part(4,4));
    const auto permit=lookup::identity(bytes.first<52>());
    const auto marker=static_cast<std::uint32_t>(part(52,4));
    const auto nonce=part(56,8), receive=part(64,8);
    const MuxKey outer{static_cast<std::uint32_t>(part(72,4)),part(76,8)};
    if (kind<PermitKind::Marker || kind>PermitKind::Ack || !lookup::shaped(permit) ||
        !nonce || !marker || receive>=permit.sequence || !outer.generation || outer.slot>=stream::lanes ||
        permit.call>call_limit || (kind<=PermitKind::Abort ? permit.call!=marker : permit.call!=marker+1)) return {};
    return PermitMessage{kind,permit,marker,nonce,receive,outer};
}
inline std::vector<std::uint8_t> encode_permit(const PermitMessage& message) {
    auto bytes=lookup::prefix(message.permit,static_cast<std::uint32_t>(message.kind),permit_bytes);
    worker::mux::append_le(bytes,message.marker_call,4);
    worker::mux::append_le(bytes,message.nonce,8);
    worker::mux::append_le(bytes,message.receive_sequence,8);
    worker::mux::append_le(bytes,message.outer.slot,4);
    worker::mux::append_le(bytes,message.outer.generation,8);
    return bytes;
}
inline PermitMessage permit_as(PermitMessage message,PermitKind kind,std::uint32_t current_call) {
    message.kind=kind;
    message.permit.call=current_call;
    return message;
}

// Separate typed negative: this sequence is the unfulfilled Receive,
// not a Permit or an admitted scope. It may validly be zero.
enum class CapacityKind : std::uint32_t { Refused=0x4e435601, Ack };
struct CapacityMessage {
    CapacityKind kind;
    lookup::Identity attempted_receive;
    std::uint64_t nonce;
    MuxKey outer;
    bool operator==(const CapacityMessage&) const = default;
};
inline constexpr std::size_t capacity_bytes=72;
inline std::optional<CapacityMessage> decode_capacity(std::span<const std::uint8_t> bytes) {
    if (bytes.size()!=capacity_bytes) return {};
    const auto part=[&](std::size_t at,std::size_t size){return worker::mux::read_le(bytes.subspan(at,size));};
    const auto kind=static_cast<CapacityKind>(part(4,4));
    const auto id=lookup::identity(bytes.first<52>());
    const auto nonce=part(52,8);
    const MuxKey outer{static_cast<std::uint32_t>(part(60,4)),part(64,8)};
    if ((kind!=CapacityKind::Refused && kind!=CapacityKind::Ack) || !id.call || id.call>call_limit ||
        id.slot>=stream::lanes || !id.domain || !id.generation || !id.task || !id.scope ||
        !nonce || !outer.generation || outer.slot>=stream::lanes) return {};
    return CapacityMessage{kind,id,nonce,outer};
}
inline std::vector<std::uint8_t> encode_capacity(const CapacityMessage& message) {
    auto bytes=lookup::prefix(message.attempted_receive,static_cast<std::uint32_t>(message.kind),capacity_bytes);
    worker::mux::append_le(bytes,message.nonce,8);
    worker::mux::append_le(bytes,message.outer.slot,4);
    worker::mux::append_le(bytes,message.outer.generation,8);
    return bytes;
}

enum class Mode { Historical, PreReceiveAbort, ControlledPermit, EscrowCapacity, EscrowRenewal, EscrowWallLease };
inline constexpr bool uses_credit_control(Mode mode) {
    return mode==Mode::EscrowRenewal || mode==Mode::EscrowWallLease;
}
inline bool uses_escrow(Mode mode) { return mode==Mode::EscrowCapacity || uses_credit_control(mode); }
inline bool uses_permit(Mode mode) { return mode==Mode::ControlledPermit || uses_escrow(mode); }

class Routes {
public:
    explicit Routes(Mode mode=Mode::Historical) : mode_(mode) {}
    struct Snapshot {
        MuxKey key;
        Clock::time_point original_deadline;
        std::uint32_t last_call;
        std::size_t body_bytes, response_bytes;
        bool input_closed, stopped, done, waiting;
        bool operator==(const Snapshot&) const = default;
    };

    struct LookupCustody {
        MuxKey outer;
        lookup::Identity admitted,identity;
        std::uint64_t lookup_key;
        Clock::time_point deadline;
        bool stopped;
        bool operator==(const LookupCustody&) const = default;
    };

    // A host-side provider may act only on the pending typed Call accepted
    // by this specific authenticated route, not on a newly supplied key.
    std::optional<LookupCustody> lookup_custody(MuxKey key) const {
        const auto* row=find(key);
        if (!row || !row->admitted) return {};
        const auto* waiting=std::get_if<Lookup>(&row->pending);
        if (!waiting) return {};
        return LookupCustody{key,*row->admitted,waiting->call.id,waiting->call.key,row->deadline,row->stopped};
    }

    // Called only once the exact authenticated Assign is committed. The
    // supplied deadline is the local conservative anchor conversion; this
    // type has no API to replace or refresh it within that generation.
    bool begin(MuxKey key, Clock::time_point original_deadline, std::size_t body_length, Clock::time_point now,
               std::uint64_t anchor_nonce=0) {
        if (key.slot >= rows_.size() || !body_length || body_length > credit::body_limit || now >= original_deadline ||
            ((uses_permit(mode_)) != (anchor_nonce!=0))) return false;
        auto& row=rows_[key.slot];
        if (row.live || row.generation==UINT64_MAX || key.generation!=row.generation+1) return false;
        row = Row{};
        row.generation=key.generation;
        row.live=true;
        row.deadline=original_deadline;
        row.expected=body_length;
        row.anchor_nonce=anchor_nonce;
        return true;
    }

    std::optional<Snapshot> snapshot(MuxKey key) const {
        const auto* row=find(key);
        if (!row) return {};
        return Snapshot{key,row->deadline,row->call,row->input,row->output,row->input_closed,row->stopped,
                        row->done,row->input_credit.pending().has_value() || row->pending.index()!=0 ||
                        row->permit_phase==PermitPhase::Waiting || row->permit_phase==PermitPhase::Settling ||
                        row->permit_phase==PermitPhase::CapacityWaiting};
    }

    // For already committed authenticated inbound frames. Copy one bounded,
    // fixed-size route record so that rejection has no bookkeeping side effect.
    bool observe(const MuxPacket& p, Clock::time_point now) {
        auto* row=find(p.key);
        if (!row || row->done || p.deadline) return false;
        auto next=*row;
        if (!apply(next,p,now)) return false;
        *row=next;
        return true;
    }

    // For outgoing frames. Sink must be the bounded nonblocking NWM2 queue:
    // false means no enqueue; never invoke application/writer code in sink.
    // No flow state advances on protocol rejection or on backpressure.
    template<class Sink>
    bool enqueue(const MuxPacket& p, Clock::time_point now, Sink&& sink) {
        auto* row=find(p.key);
        if (!row || row->done || p.deadline ||
            (row->ingress_abort && p.direction==Direction::WorkerToHost && p.kind==FrameKind::Call))
            return false; // A peer may observe a crossed credit; the worker cannot publish one after Cancel.
        auto next=*row;
        if (!apply(next,p,now) || !sink(p)) return false;
        *row=next;
        return true;
    }

    // External WIRE retirement must succeed before recycling the route.
    // This does not take a provider ticket or release physical SQLite debt,
    // an HTTP owner, or an App scope (all have their own authoritative owner).
    template<class RetireWire>
    bool retire(MuxKey key, RetireWire&& retire_wire) {
        auto* row=find(key);
        if (!row || !row->done || outstanding(*row) || !retire_wire(key)) return false;
        *row=Row{};
        row->generation=key.generation;
        return true;
    }

private:
    struct Lookup { lookup::Call call; };
    enum class PermitPhase { None, Waiting, Granted, Aborting, Settling, Acked, CapacityWaiting, CapacityAcked };
    struct Marker { lookup::Identity identity; };
    using Pending = std::variant<std::monostate,Marker,Lookup,stream::Message>;
    struct Row {
        std::uint64_t generation=0;
        Clock::time_point deadline{};
        std::size_t expected=0,input=0,output=0,offered_bytes=0,chunks=0;
        std::uint32_t call=0;
        std::uint64_t sequence_floor=0,anchor_nonce=0;
        std::optional<PermitMessage> permit_marker;
        std::optional<CapacityMessage> capacity_refusal;
        PermitPhase permit_phase=PermitPhase::None;
        credit::CreditWindow input_credit{};
        std::optional<lookup::Identity> admitted;
        Pending pending{};
        std::optional<Lease::Kind> frame;
        bool live=false,input_closed=false,looked_up=false,opened=false,finished=false;
        bool stopped=false,head=false,response_closed=false,done=false,ingress_abort=false;
    };

    const Row* find(MuxKey key) const {
        if (key.slot>=rows_.size()) return nullptr;
        const auto& row=rows_[key.slot];
        return row.live && row.generation==key.generation ? &row : nullptr;
    }
    Row* find(MuxKey key) { return const_cast<Row*>(std::as_const(*this).find(key)); }

    static bool outstanding(const Row& row) {
        return row.input_credit.pending().has_value() || row.pending.index()!=0 || row.frame.has_value() ||
            row.permit_phase==PermitPhase::Waiting || row.permit_phase==PermitPhase::Settling ||
            row.permit_phase==PermitPhase::CapacityWaiting;
    }
    static bool same_scope(const lookup::Identity& a, const Lease::Receipt& b) {
        return b.request==ScopedAppRegistry::Key{a.domain,a.generation,a.slot} &&
               b.scope==ScopedAppRegistry::Origin{a.task,a.scope};
    }
    static std::uint32_t next_call(const Row& row) { return row.call < call_limit ? row.call+1 : 0; }

    bool worker_call(Row& row,const MuxPacket& p,bool expired) const {
        const auto number=next_call(row);
        if (!number || row.pending.index()!=0) return false;
        if (!row.input_closed) {
            if (row.ingress_abort ? row.head : (row.stopped || expired)) return false;
            // On the host, an already issued Call may cross Empty Cancel.
            // Only the exact one pending credit can precede the fence.
            const auto permit=credit::decode_credit(p.body);
            if (!permit || !row.input_credit.accept_published(*permit,row.call,row.input,row.expected)) return false;
        } else if (uses_escrow(mode_) && row.permit_phase==PermitPhase::None &&
                   decode_capacity(p.body).has_value()) {
            const auto message=*decode_capacity(p.body);
            if (expired || row.stopped || row.input_credit.pending() || message.kind!=CapacityKind::Refused ||
                message.outer!=p.key || message.nonce!=row.anchor_nonce || message.attempted_receive.call!=number)
                return false;
            row.capacity_refusal=message;
            row.permit_phase=PermitPhase::CapacityWaiting;
            row.stopped=true; // No other effect or writer may follow.
        } else if (uses_permit(mode_) && row.permit_phase!=PermitPhase::Granted) {
            const auto message=decode_permit(p.body);
            if (!message || message->outer!=p.key || message->nonce!=row.anchor_nonce ||
                message->permit.call!=number || expired) return false;
            if (row.permit_phase==PermitPhase::None && message->kind==PermitKind::Marker) {
                row.permit_marker=*message;
                row.permit_phase=PermitPhase::Waiting;
            } else if (row.permit_phase==PermitPhase::Aborting && row.permit_marker &&
                       *message==permit_as(*row.permit_marker,PermitKind::Settled,number)) {
                row.permit_phase=PermitPhase::Settling;
            } else return false;
        } else if (!row.admitted) {
            const auto mark=admission(p.body);
            if (row.stopped || expired || row.input_credit.pending() || !mark || mark->call!=number) return false;
            row.pending=Marker{*mark};
        } else if (!row.frame) {
            if (row.stopped || expired || row.looked_up || row.opened || row.head) return false;
            const auto& id=*row.admitted;
            const auto decoded=lookup::decode_call(p,{p.key,number,id.slot,id.domain,id.generation,id.task,id.scope,
                                                     row.sequence_floor});
            if (!decoded) return false;
            row.looked_up=true;
            row.sequence_floor=decoded->id.sequence;
            row.pending=Lookup{*decoded};
        } else {
            // A writer data frame already committed before Cancel retains
            // its exact terminal Call, but cannot authorize physical output.
            const auto decoded=stream::decode_bounded(p.body,call_limit);
            if ((expired && !row.stopped) || !decoded || !decoded->success || decoded->call!=number ||
                decoded->receipt.kind!=row.frame || !same_scope(*row.admitted,decoded->receipt) ||
                decoded->receipt.sequence<=row.sequence_floor) return false;
            row.sequence_floor=decoded->receipt.sequence;
            row.pending=*decoded;
        }
        row.call=number;
        return true;
    }

    bool host_return(Row& row,const MuxPacket& p,bool expired) const {
        if (row.input_credit.pending()) {
            if (row.ingress_abort && !row.head) return false; // Exact terminal echo follows the fence.
            const auto permit=credit::decode_credit(p.body);
            if (!permit || (!row.stopped && expired) || !row.input_credit.echo(*permit)) return false;
            if (row.stopped) row.input_credit.clear();
            return true;
        }
        if (uses_escrow(mode_) && row.permit_phase==PermitPhase::CapacityWaiting) {
            if (!row.capacity_refusal || expired) return false;
            auto expected=*row.capacity_refusal;
            expected.kind=CapacityKind::Ack;
            if (decode_capacity(p.body)!=expected) return false;
            row.permit_phase=PermitPhase::CapacityAcked;
            return true;
        }
        if (uses_permit(mode_) && row.permit_phase!=PermitPhase::Granted) {
            const auto message=decode_permit(p.body);
            if (!message || !row.permit_marker || expired ||
                *message!=permit_as(*row.permit_marker,message->kind,row.call)) return false;
            if (row.permit_phase==PermitPhase::Waiting && message->kind==PermitKind::Grant) {
                row.admitted=message->permit;
                row.sequence_floor=message->permit.sequence;
                row.permit_phase=PermitPhase::Granted;
            } else if (row.permit_phase==PermitPhase::Waiting && message->kind==PermitKind::Abort) {
                row.stopped=true;
                row.permit_phase=PermitPhase::Aborting;
            } else if (row.permit_phase==PermitPhase::Settling && message->kind==PermitKind::Ack) {
                row.permit_phase=PermitPhase::Acked;
            } else return false;
            return true;
        }
        if (const auto* waiting=std::get_if<Marker>(&row.pending)) {
            if ((!row.stopped && expired) || admission(p.body)!=waiting->identity) return false;
            row.admitted=waiting->identity;
            row.sequence_floor=waiting->identity.sequence;
        } else if (const auto* waiting=std::get_if<Lookup>(&row.pending)) {
            const auto result=lookup::decode_reply(p,p.key,waiting->call.id);
            if (!result || (!row.stopped && expired) ||
                (row.stopped && result->result!=lookup::Result{lookup::Error::Cancelled})) return false;
        } else if (const auto* waiting=std::get_if<stream::Message>(&row.pending)) {
            const auto ack=stream::decode_bounded(p.body,call_limit);
            if (!ack || ack->call!=waiting->call || ack->receipt!=waiting->receipt ||
                (row.stopped ? ack->success : (!ack->success || expired))) return false;
            if (ack->success) {
                switch (ack->receipt.kind) {
                case Lease::Kind::Open: row.opened=true; break;
                case Lease::Kind::Chunk: row.output+=row.offered_bytes; ++row.chunks; break;
                case Lease::Kind::Finish: row.finished=true; break;
                }
            }
            row.frame.reset();
            row.offered_bytes=0;
        } else return false;
        row.pending=std::monostate{};
        return true;
    }

    bool apply(Row& row,const MuxPacket& p,Clock::time_point now) const {
        const bool expired=now>=row.deadline;
        if (p.direction==Direction::HostToWorker) {
            switch (p.kind) {
            case FrameKind::Return: return host_return(row,p,expired);
            case FrameKind::BodyChunk:
                if (row.stopped || expired || row.input_closed || !row.input_credit.permits(p.body.size())) return false;
                row.input+=p.body.size();
                row.input_credit.clear();
                return true;
            case FrameKind::BodyEnd:
                if (!p.body.empty() || row.input_closed || row.input_credit.pending() ||
                    (row.ingress_abort && !row.head) ||
                    (!row.stopped && (expired || row.input!=row.expected))) return false;
                row.input_closed=true;
                return true;
            case FrameKind::Cancel:
                if (!p.body.empty() || row.stopped || row.finished ||
                    (uses_permit(mode_) && row.permit_phase!=PermitPhase::Granted)) return false;
                row.stopped=true;
                row.ingress_abort=mode_==Mode::PreReceiveAbort && !row.input_closed &&
                    !row.admitted && row.pending.index()==0 && !row.frame && !row.head;
                row.input_credit.close_worker_input();
                return true;
            default: return false;
            }
        }
        if (p.direction!=Direction::WorkerToHost) return false;
        if (p.kind==FrameKind::Call) return worker_call(row,p,expired);
        if (row.ingress_abort && p.kind==FrameKind::Head) {
            if (row.head || row.input_closed || row.pending.index()!=0 || row.frame) return false;
            const auto h=worker::decode_head(p.body);
            if (!h || h->status!=499 || h->body_length!=0 || !h->headers.empty()) return false;
            // A diagnostic wire fence, not a response. The child's ordered
            // output places it after the last already published credit.
            row.head=true;
            return true;
        }
        if (outstanding(row) || !row.input_closed ||
            (uses_permit(mode_) && (row.permit_phase==PermitPhase::Acked ||
                                   row.permit_phase==PermitPhase::CapacityAcked) && expired)) return false;
        switch (p.kind) {
        case FrameKind::Head: {
            if (row.head) return false;
            const auto h=worker::decode_head(p.body);
            if (!h) return false;
            if (row.stopped) {
                const bool permit_abort=uses_permit(mode_) && row.permit_phase!=PermitPhase::Granted;
                const bool controlled_settled=row.permit_phase==PermitPhase::Acked ||
                    row.permit_phase==PermitPhase::CapacityAcked;
                if ((permit_abort ? (expired || !controlled_settled || h->status!=abort_envelope_status) :
                     (h->status!=503 && h->status!=504)) || h->body_length!=0 || !h->headers.empty()) return false;
            } else {
                if (expired || !row.admitted || h->status!=200 || h->body_length!=-1 ||
                    h->headers.size()!=1 || h->headers.front().first!="Content-Type" ||
                    h->headers.front().second!=stream::media) return false;
                row.frame=Lease::Kind::Open;
            }
            row.head=true;
            return true;
        }
        case FrameKind::BodyChunk:
            if (row.stopped || expired || !row.opened || row.response_closed ||
                p.body.empty() || p.body.size()>Lease::chunk_limit || row.chunks>=Lease::chunks_limit ||
                p.body.size()>Lease::bytes_limit-row.output ||
                !nvr::valid_utf8({reinterpret_cast<const char*>(p.body.data()),p.body.size()})) return false;
            row.offered_bytes=p.body.size();
            row.frame=Lease::Kind::Chunk;
            return true;
        case FrameKind::BodyEnd:
            if (!p.body.empty() || !row.head || row.response_closed) return false;
            if (!row.stopped) {
                if (expired || !row.opened) return false;
                row.frame=Lease::Kind::Finish;
            }
            row.response_closed=true;
            return true;
        case FrameKind::Done:
            if (!p.body.empty() || !row.response_closed || (!row.stopped && !row.finished)) return false;
            row.done=true;
            return true;
        default: return false;
        }
    }

    Mode mode_;
    std::array<Row,stream::lanes> rows_{};
};

} // namespace neura::server::reviewed_lookup_wire
#endif
