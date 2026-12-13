#pragma once

#ifdef __linux__

#include "nvm/reactor_wakeup.hpp"
#include "nvm/providers.hpp"
#include "server/bodyless_app_exchange.hpp"
#include "server/bounded_ingress_wire.hpp"
#include "server/native_app_response_fixture.hpp"
#include "server/request_execution.hpp"
#include "server/worker_mux_socket.hpp"
#include "server/worker_mux_clock.hpp"

#include <array>
#include <map>
#include <poll.h>
#include <sys/random.h>

namespace neura::server::worker {

// Deliberately narrow local worker. An embedding supervisor must supply an
// authenticated channel in a dedicated process and a reviewed frozen image.
// No production HTTP, user filesystem or credentials are bound. The
// worker profiles admit only typed numeric input, or buffered bodyless App.
class WorkerMuxLoop {
public:
    enum class Stop { Drained, Disconnected, Broken, Deadline };
    enum class Profile { Numeric, BodylessApp, IsolatedDispatchFixture, BoundedIngressFixture, CreditedIngress };
    enum class Deadlines { Untimed, SharedMonotonic, Conservative };
    struct Outcome {
        Stop reason;
        std::size_t admitted, rejected, cleaned, abandoned, wakeups, expired;
    };

    static constexpr std::string_view input_service = "neura.worker.input_i32";
    static constexpr std::uint32_t input_operation = 0x4e574d01;
    // Permission to run the already bound App Next, never guest value data.
    static constexpr std::uint32_t fixture_next_operation = 0x4e574d02;
    // A one-shot observation of the already parked real BodyReader, not
    // body data supplied by an untrusted provider.
    static constexpr std::uint32_t fixture_body_wait_operation = 0x4e574d03;

    // As with WorkerMuxSocket, descriptor ownership transfers on entry.
    WorkerMuxLoop(int descriptor, MuxLimits limits, std::size_t packet_bytes, std::size_t bytes_per_pump,
                  std::shared_ptr<const nvr::Image> image, std::size_t drain_after,
                  Profile profile = Profile::Numeric, Deadlines deadlines = Deadlines::Untimed,
                  std::shared_ptr<NativeAppResponseGate> test_native_response = {})
        : socket_(descriptor, PeerRole::Worker, limits, packet_bytes, bytes_per_pump),
          image_(std::move(image)), slots_(limits.slots), call_limit_(limits.stream_calls),
          reply_bytes_(std::min<std::uint64_t>(limits.body_bytes, max_body_chunk_bytes)),
          frame_payload_(packet_bytes - mux_prefix - frame_header_bytes),
          drain_after_(drain_after), profile_(profile), deadlines_(deadlines),
          test_native_response_(std::move(test_native_response)), dispatch_(std::make_shared<RequestExecution::Dispatch>(
              slots_.size(), nvm::ResourceBudget(worker_budget(slots_.size())))),
          mailbox_(1), publisher_(mailbox_.subscribe().value()), watch_(mailbox_.watch()) {
        if (!image_ || !drain_after_ || limits.body_bytes < 4 ||
            (test_native_response_ && profile_ != Profile::BodylessApp) ||
            ((fixture_dispatch() || bounded_body()) && deadlines_ != Deadlines::Conservative) ||
            (bounded_body() && limits.body_bytes < BodylessAppExchange::max_bounded_ingress))
            throw std::invalid_argument("invalid local multiplexed worker configuration");
        if (deadlines_ == Deadlines::SharedMonotonic) {
            const auto local = MuxClock::self();
            if (!local || MuxClock::peer(socket_.descriptor()) != local || !MuxClock::now())
                throw std::invalid_argument("worker cannot share the supervisor's Linux monotonic time namespace");
        }
        if (deadlines_ == Deadlines::Conservative &&
            (!MuxClock::local_stream(socket_.descriptor()) || !MuxClock::now()))
            throw std::invalid_argument("conservative worker deadlines need a local monotonic socket");
        if (bodyless()) {
            nvm::ServerRequest probe;
            probe.method = "GET";
            probe.scheme = "http";
            probe.target = "/";
            const auto providers = BodylessAppExchange::providers(*image_, make_app(std::move(probe)));
            if (fixture_dispatch() && std::ranges::count_if(providers, is_app_next) != 1)
                throw std::invalid_argument("isolated dispatch fixture requires the exact typed App Next import");
            if (bounded_body() && std::ranges::count_if(providers, [](const auto& service) {
                return service->signature().name == "neura.http.server.body.read" && service->signature().version == 1;
            }) != 1) throw std::invalid_argument("bounded ingress requires the exact typed App BodyReader import");
        }
    }

    int wake_descriptor() const { return watch_.descriptor(); }

    Outcome run(Clock::time_point deadline) {
        if (used_) throw std::logic_error("worker loop can only run once");
        used_ = true;
        Stop reason = Stop::Deadline;
        if (deadlines_ == Deadlines::Conservative && !announce_anchor(deadline)) {
            if (test_native_response_) test_native_response_->close();
            return {Stop::Broken, 0, 0, 0, 0, 0, 0};
        }
        while (Clock::now() < deadline) {
            std::array<nvm::ReactorWakeup::Key, 1> events;
            const auto wakes = mailbox_.drain(events).count;
            wakeups_ += wakes;
            bool progress = wakes != 0;
            if (!expire_requests()) { reason = Stop::Broken; break; }

            const auto read = socket_.read_once();
            if (const auto failure = stopped(read)) { reason = *failure; break; }
            if (const auto key = socket_.received()) {
                auto frame = socket_.pop(*key);
                if (!frame || !process(*key, std::move(*frame), socket_.received_deadline())) { reason = Stop::Broken; break; }
            }
            progress |= read == MuxIo::Progress || read == MuxIo::Retry;

            // Only the explicit fixture can supply a native App gate.
            // Observe control cancellation and recheck the validated
            // deadline before waking providers. The run loop rechecks
            // deadlines again before any resumed App can commit.
            if (test_native_response_) {
                if (!expire_requests()) { reason = Stop::Broken; break; }
                const auto native = test_native_response_->pump(4);
                progress |= native.ready != 0 || native.stale != 0;
            }

            bool clock_ok = true;
            for (unsigned turn = 0; turn < 8; ++turn) {
                if (!expire_requests()) { clock_ok = false; break; }
                if (!run_one()) break;
                progress = true;
            }
            if (!clock_ok || !expire_requests()) { reason = Stop::Broken; break; }
            const auto before = output();
            if (before == MuxResult::Protocol) { reason = Stop::Broken; break; }
            progress |= before == MuxResult::Accepted;

            const auto write = socket_.write_once();
            if (const auto failure = stopped(write)) { reason = *failure; break; }
            progress |= write == MuxIo::Progress || write == MuxIo::Retry;

            for (auto& slot : slots_) {
                if (slot.key && slot.done_queued && socket_.retire(*slot.key)) {
                    slot = Slot{};
                    ++cleaned_;
                    progress = true;
                }
            }
            if (draining() && !has_slots() && !socket_.writing()) { reason = Stop::Drained; break; }
            if (progress) continue;

            std::array<pollfd, 3> fds{{
                {socket_.descriptor(), static_cast<short>(POLLIN | (socket_.writing() ? POLLOUT : 0)), 0},
                {watch_.descriptor(), POLLIN, 0},
                {test_native_response_ ? test_native_response_->watch_descriptor() : -1, POLLIN, 0},
            }};
            const auto watched = test_native_response_ ? fds.size() : fds.size() - 1;
            // Recheck the absolute process deadline after interrupted waits.
            const auto ms = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now()).count();
            auto timeout = static_cast<int>(std::clamp<std::int64_t>(ms, 0, INT32_MAX));
            if (timed()) {
                const auto now = MuxClock::now();
                if (!now) { reason = Stop::Broken; break; }
                for (const auto& slot : slots_) {
                    if (!can_expire(slot)) continue;
                    const auto nanos = slot.due_ns > *now ? slot.due_ns - *now : 0;
                    timeout = std::min(timeout, static_cast<int>((nanos + 999999) / 1000000));
                }
            }
            if (::poll(fds.data(), watched, timeout) < 0 && errno != EINTR) { reason = Stop::Broken; break; }
        }
        // Disconnect/timeout is a worker-level failure. Cancel every live
        // local execution before destroying queues. Outstanding peer
        // operations must be invalidated by the supervising endpoint.
        std::size_t abandoned = 0;
        for (auto& slot : slots_) if (cancel_execution(slot)) ++abandoned;
        while (dispatch_->active() && run_one()) {}
        if (dispatch_->active()) throw std::logic_error("could not retire cancelled worker executions");
        mailbox_.close();
        if (test_native_response_) {
            // Keep terminal accounting distinct from object destruction.
            // The owning executions have released their physical provider
            // receipts above; release slot-level owners before checking
            // that the private native socket can actually be closed.
            for (auto& slot : slots_) slot = Slot{};
            test_native_response_->close();
        }
        return {reason, admitted_, rejected_, cleaned_, abandoned, wakeups_, expired_};
    }

private:
    struct Call {
        std::shared_ptr<RequestReadiness> wake;
        std::optional<nvm::HostCompletion> answer;
        bool cancelled = false;
        std::uint64_t vm_sequence = 0;
    };

    struct Slot {
        std::optional<MuxKey> key;
        RequestExecution::Dispatch::Id id;
        std::uint64_t sequence = 0, due_ns = 0;
        std::uint32_t last_call = 0, status = 500;
        std::map<std::uint32_t, std::shared_ptr<Call>> calls;
        std::deque<Frame> out;
        std::optional<BodylessAppExchange::Response> response;
        std::shared_ptr<BodylessAppExchange> app;
        std::optional<bounded_ingress::Credit> body_credit{};
        std::size_t body_received = 0, body_expected = 0;
        bool body_credit_accepted = false;
        std::shared_ptr<NativeAppResponseGate::Owner> native_response_owner;
        bool started = false, cancelled = false, finished = false, terminal = false, done_queued = false;
        bool expired = false, head_committed = false, input_ended = false;
    };

    class Input final : public AsyncRequestService {
    public:
        Input(Slot& slot, std::size_t limit) : slot_(slot), limit_(limit) {}
        const nvm::HostSignature& signature() const override { return signature_; }

        Started begin_async(const nvm::HostRequest&, std::shared_ptr<RequestReadiness> wake) override {
            const auto now = slot_.due_ns ? MuxClock::now() : std::optional<std::uint64_t>{0};
            if (!now || (slot_.due_ns && *now >= slot_.due_ns))
                return nvm::HostCompletion::failed({nvm::host_error::timed_out, {}, {}});
            if (slot_.calls.size() == limit_ || slot_.last_call == UINT32_MAX)
                return nvm::HostCompletion::failed({nvm::host_error::other, {}, {}});
            auto call = std::make_shared<Call>();
            call->wake = std::move(wake);
            const auto id = ++slot_.last_call;
            slot_.calls.emplace(id, call);
            Frame frame{FrameKind::Call, {}};
            mux::append_le(frame.body, id, 4);
            mux::append_le(frame.body, input_operation, 4);
            slot_.out.push_back(std::move(frame));
            nvm::PendingOperation pending;
            pending.attempt = [call = std::move(call)](bool cancel) -> std::optional<nvm::HostCompletion> {
                if (cancel) call->cancelled = true;
                return call->answer;
            };
            return pending;
        }

    private:
        Slot& slot_;
        std::size_t limit_;
        nvm::HostSignature signature_{std::string(input_service), 1, {},
                                      {nvr::TypeKind::Signed, 32}, {nvr::TypeKind::Unsigned, 32}};
    };

    static bool is_app_next(const std::unique_ptr<AsyncRequestService>& provider) {
        const auto& signature = provider->signature();
        return signature.name == "neura.http.server.next" && signature.version == 1;
    }

    bool fixture_dispatch() const { return profile_ == Profile::IsolatedDispatchFixture; }
    bool bodyless() const { return profile_ != Profile::Numeric; }
    bool bounded_body() const { return profile_ == Profile::BoundedIngressFixture || credited_body(); }
    bool fixture_body_wait() const { return profile_ == Profile::BoundedIngressFixture; }
    bool credited_body() const { return profile_ == Profile::CreditedIngress; }

    class GatedNext final : public AsyncRequestService {
    public:
        GatedNext(Slot& slot, std::unique_ptr<AsyncRequestService> approved)
            : slot_(slot), approved_(std::move(approved)) {}
        const nvm::HostSignature& signature() const override { return approved_->signature(); }

        Started begin_async(const nvm::HostRequest& request, std::shared_ptr<RequestReadiness> wake) override {
            if (!request.arguments.empty()) return denied(nvm::host_error::invalid_input);
            if (slot_.cancelled || slot_.expired) return denied(nvm::host_error::cancelled);
            const auto now = MuxClock::now();
            if (!now || *now >= slot_.due_ns) return denied(nvm::host_error::timed_out);
            if (slot_.last_call) return approved_->begin_async(request, std::move(wake));
            auto call = std::make_shared<Call>();
            call->wake = std::move(wake);
            call->vm_sequence = request.sequence;
            constexpr std::uint32_t id = 1;
            Frame frame{FrameKind::Call, {}};
            mux::append_le(frame.body, id, 4);
            mux::append_le(frame.body, fixture_next_operation, 4);
            mux::append_le(frame.body, request.sequence, 8);
            slot_.calls.emplace(id, call);
            slot_.out.push_back(std::move(frame));
            slot_.last_call = id;
            nvm::PendingOperation pending;
            pending.attempt = [call = std::move(call), approved = approved_, request, slot = &slot_](bool cancel)
                -> std::optional<nvm::HostCompletion> {
                if (cancel || slot->cancelled || slot->expired) {
                    call->cancelled = true;
                    return denied(nvm::host_error::cancelled);
                }
                if (!call->answer) return {};
                const auto observed = MuxClock::now();
                if (!observed || *observed >= slot->due_ns) return denied(nvm::host_error::timed_out);
                auto result = approved->begin_async(request, call->wake);
                if (auto* completion = std::get_if<nvm::HostCompletion>(&result)) return std::move(*completion);
                throw std::logic_error("fixed App Next provider unexpectedly deferred");
            };
            return pending;
        }
    private:
        static nvm::HostCompletion denied(std::uint32_t code) {
            return nvm::HostCompletion::failed({code, {}, {}});
        }
        Slot& slot_;
        std::shared_ptr<AsyncRequestService> approved_;
    };

    // Once a Call moves into the socket writer it owns physical credit
    // until a Return. Never retain that credit for an unsent Call.
    static void discard_unsent_calls(Slot& slot) {
        std::erase_if(slot.out, [&](const Frame& frame) {
            if (frame.kind != FrameKind::Call) return false;
            slot.calls.erase(static_cast<std::uint32_t>(mux::read_le(std::span(frame.body).first(4))));
            return true;
        });
    }

    void offer_body_credit(Slot& slot) {
        if (slot.body_credit || slot.cancelled || slot.expired || slot.body_received >= slot.body_expected)
            return;
        const bounded_ingress::Credit credit{++slot.last_call, static_cast<std::uint32_t>(slot.body_received),
            static_cast<std::uint32_t>(std::min(bounded_ingress::chunk_limit, slot.body_expected - slot.body_received))};
        slot.body_credit = credit;
        slot.calls.emplace(credit.call, std::make_shared<Call>());
        slot.out.push_back({FrameKind::Call, bounded_ingress::encode_credit(credit)});
    }

    bool process(MuxKey key, Frame frame, std::optional<MuxDeadline> deadline) {
        if (key.slot >= slots_.size()) return false;
        auto& slot = slots_[key.slot];
        if (frame.kind == FrameKind::Assign) {
            auto assign = decode_assign(frame.body);
            if (slot.key || !assign || assign->deadline < 0 || (!timed() && (deadline || assign->deadline != 0))) return false;
            if (bounded_body()) {
                if (!BodylessAppExchange::bounded_ingress_size(*assign)) return false;
            } else if (assign->body_length != 0 || (bodyless() && !BodylessAppExchange::supported(*assign, timed())))
                return false;
            bool late = false;
            if (timed()) {
                const auto now = MuxClock::now();
                if (!deadline || !now) return false;
                std::optional<std::uint64_t> due;
                if (deadlines_ == Deadlines::Conservative) due = MuxClock::anchored_due(anchor_, *now, anchor_keys_, *deadline);
                else if (MuxClock::supported(socket_.descriptor(), *deadline, *now)) due = deadline->bound_ns;
                // Verification and transport took time. Grant only what
                // still remains on the validated worker clock.
                const auto admitted_at = MuxClock::now();
                if (!due || !admitted_at) return false;
                late = *admitted_at >= *due;
                slot.due_ns = *due;
            }
            slot.key = key;
            if (late) expire(slot);
            else if (draining()) { slot.status = 503; slot.finished = true; ++rejected_; }
            else {
                ++admitted_;
                if (bounded_body()) {
                    slot.body_expected = *BodylessAppExchange::bounded_ingress_size(*assign);
                    std::function<void(std::uint64_t)> on_park;
                    if (fixture_body_wait()) on_park = [&slot](std::uint64_t sequence) {
                            auto call = std::make_shared<Call>();
                            call->vm_sequence = sequence;
                            constexpr std::uint32_t id = 1;
                            Frame observation{FrameKind::Call, {}};
                            mux::append_le(observation.body, id, 4);
                            mux::append_le(observation.body, fixture_body_wait_operation, 4);
                            mux::append_le(observation.body, sequence, 8);
                            slot.calls.emplace(id, std::move(call));
                            slot.out.push_back(std::move(observation));
                        };
                    slot.app = BodylessAppExchange::bounded_ingress(
                        std::move(*assign), reply_bytes_, frame_payload_, std::move(on_park));
                    start(slot); // a real BodyReader may park before the first wire chunk
                    if (credited_body()) offer_body_credit(slot);
                } else if (bodyless()) slot.app = make_app(std::move(*assign));
            }
            return true;
        }
        if (slot.key != key) return false;
        switch (frame.kind) {
        case FrameKind::BodyChunk:
            if (!bounded_body()) return false;
            if (slot.expired || slot.cancelled || (!slot.app && slot.finished)) return true;
            if (credited_body() && (!slot.body_credit || !slot.body_credit_accepted ||
                frame.body.empty() || frame.body.size() > slot.body_credit->maximum)) return false;
            if (!slot.app || !slot.app->ingress_bytes(frame.body)) return false;
            if (credited_body()) {
                slot.body_received += frame.body.size();
                slot.body_credit.reset();
                slot.body_credit_accepted = false;
                offer_body_credit(slot);
            }
            return true;
        case FrameKind::BodyEnd:
            slot.input_ended = true;
            if (bounded_body()) {
                if (slot.app && !slot.cancelled && !slot.expired && !slot.app->ingress_end()) return false;
                slot.started = true;
            } else if (!slot.finished) start(slot);
            else slot.started = true;
            return true;
        case FrameKind::Cancel:
            slot.cancelled = true;
            if (bounded_body() && !slot.head_committed) {
                slot.response.reset();
                slot.status = slot.expired ? 504 : 499;
            }
            if (fixture_dispatch() || bounded_body()) discard_unsent_calls(slot);
            if ((slot.id && !slot.finished) || bounded_body()) cancel_execution(slot);
            return true;
        case FrameKind::Return: {
            const auto bytes = std::span(frame.body);
            if (credited_body()) {
                const auto credit = bounded_ingress::decode_credit(bytes);
                if (!credit || slot.body_credit != credit || !slot.calls.erase(credit->call) ||
                    slot.body_credit_accepted)
                    return false;
                slot.body_credit_accepted = true;
                return true;
            }
            if ((fixture_dispatch() || fixture_body_wait()) ? bytes.size() != 20 :
                (bytes.size() != 8 && bytes.size() != 12)) return false;
            const auto id = static_cast<std::uint32_t>(mux::read_le(bytes.first(4)));
            const auto code = static_cast<std::uint32_t>(mux::read_le(bytes.subspan(4, 4)));
            const auto found = slot.calls.find(id);
            if (found == slot.calls.end()) return false;
            if (fixture_dispatch() || fixture_body_wait()) {
                if (code || mux::read_le(bytes.subspan(8, 4)) != 1 ||
                    mux::read_le(bytes.subspan(12, 8)) != found->second->vm_sequence) return false;
            } else if (code ? bytes.size() != 8 : bytes.size() != 12) return false;
            auto call = std::move(found->second);
            slot.calls.erase(found);
            if (fixture_body_wait()) return true; // only discharges the native-neutral witness
            if (!slot.expired && !call->cancelled) {
                call->answer = code ? nvm::HostCompletion::failed({code, {}, {}})
                                    : nvm::HostCompletion::ok({mux::read_le(bytes.subspan(8, 4)), {}, {}});
                call->wake->signal();
            }
            return true;
        }
        default:
            return false;
        }
    }

    void start(Slot& slot) {
        slot.started = true;
        if (slot.cancelled) {
            slot.status = 499;
            slot.finished = true;
            return;
        }
        RequestExecution::Services providers;
        if (slot.app) {
            if (test_native_response_) {
                slot.native_response_owner = test_native_response_->owner();
                providers = NativeAppResponseGate::providers(*image_, slot.app, test_native_response_,
                                                              slot.native_response_owner);
            } else {
                providers = BodylessAppExchange::providers(*image_, slot.app);
                if (fixture_dispatch()) {
                    const auto next = std::ranges::find_if(providers, is_app_next);
                    if (next == providers.end()) throw std::logic_error("isolated App Next lost its verified provider");
                    *next = std::make_unique<GatedNext>(slot, std::move(*next));
                }
            }
        } else {
            providers.push_back(std::make_unique<Input>(slot, call_limit_));
        }
        auto context = std::make_unique<RequestExecution>(image_, std::span<const std::string>{}, std::move(providers),
            RequestExecution::Limits{128, 200000, 65536, call_limit_}, [this, &slot](std::optional<nvm::Event> event) {
                if (fixture_body_wait()) discard_unsent_calls(slot);
                slot.finished = true;
                slot.id.reset();
                if (slot.expired) return;
                if (!event) slot.status = 499;
                else if (event->kind == nvm::Event::Kind::Completed) {
                    if (slot.app) {
                        // Nothing reaches the peer until a complete response
                        // and successful VM termination are both known.
                        if (event->status == 0) slot.response = slot.app->take_response();
                        if (slot.response) slot.status = slot.response->status;
                    } else {
                        slot.status = 200;
                        std::vector<std::uint8_t> packed;
                        mux::append_le(packed, static_cast<std::uint32_t>(event->status), 4);
                        slot.response = BodylessAppExchange::Response{200, {}, {packed.begin(), packed.end()}};
                    }
                }
            });
        slot.id = dispatch_->admit(context);
        if (!slot.id) throw std::logic_error("worker slot did not reserve execution capacity");
    }

    std::shared_ptr<BodylessAppExchange> make_app(nvm::ServerRequest request) const {
        return std::make_shared<BodylessAppExchange>(std::move(request), reply_bytes_, frame_payload_, timed());
    }

    bool run_one() {
        bool parked = false;
        const bool ran = dispatch_->run_one([&](RequestExecution& context, auto ticket, bool cancelled) {
            const auto step = context.step(ticket, cancelled, dispatch_, [publisher = publisher_] { (void)publisher.notify(); });
            parked = step == RequestExecution::Dispatch::Step::Park;
            return step;
        });
        if (test_native_response_ && parked) test_native_response_->acknowledge_park();
        return ran;
    }

    // Scan bounded slot storage round-robin. Any transport backpressure
    // leaves this frame (and its sequence) uncommitted in the slot.
    MuxResult output() {
        if (socket_.writing()) return MuxResult::Backpressure;
        for (std::size_t count = 0; count < slots_.size(); ++count) {
            auto& slot = slots_[out_pos_];
            out_pos_ = (out_pos_ + 1) % slots_.size();
            if (!slot.key) continue;
            if (slot.finished && slot.started && (!bounded_body() || slot.input_ended) &&
                !slot.terminal && slot.calls.empty() && !slot.id) {
                slot.terminal = true;
                if (slot.response) {
                    auto& response = *slot.response;
                    slot.out.push_back({FrameKind::Head, encode_head({response.status, std::move(response.headers),
                         static_cast<std::int64_t>(response.body.size())})});
                    if (!response.body.empty())
                        slot.out.push_back({FrameKind::BodyChunk, {response.body.begin(), response.body.end()}});
                    slot.response.reset();
                } else {
                    slot.out.push_back({FrameKind::Head, encode_head({slot.status, {}, 0})});
                }
                slot.out.push_back({FrameKind::BodyEnd, {}});
                slot.out.push_back({FrameKind::Done, {}});
            }
            if (slot.out.empty()) continue;
            if (can_expire(slot)) {
                const auto now = MuxClock::now();
                if (!now) return MuxResult::Protocol;
                if (*now >= slot.due_ns) {
                    expire(slot);
                    // A local transition which needs another pump.
                    return MuxResult::Accepted;
                }
            }
            const auto& frame = slot.out.front();
            if ((fixture_dispatch() || fixture_body_wait()) && frame.kind == FrameKind::Call && !dispatch_->parked(slot.id))
                continue;
            const auto result = socket_.queue({*slot.key, Direction::WorkerToHost, slot.sequence, frame.kind, frame.body});
            if (result == MuxResult::Accepted) {
                ++slot.sequence;
                slot.head_committed |= frame.kind == FrameKind::Head;
                slot.done_queued = frame.kind == FrameKind::Done;
                slot.out.pop_front();
                return result;
            }
            if (result != MuxResult::Backpressure) return MuxResult::Protocol;
        }
        return MuxResult::Backpressure;
    }

    bool timed() const { return deadlines_ != Deadlines::Untimed; }

    bool announce_anchor(Clock::time_point end) {
        const auto now = MuxClock::now();
        if (!now || !*now) return false;
        // The anchor precedes every byte of the announcement and therefore
        // precedes the host's later sample, regardless of socket delay.
        anchor_ = *now;
        std::uint64_t nonce = 0;
        // Tokens are tied to this worker incarnation and cannot be reused
        // after matching one Assign. Do not fall back to clock IDs on RNG error.
        if (::getrandom(&nonce, sizeof(nonce), GRND_NONBLOCK) != sizeof(nonce)) return false;
        const auto prefix = (nonce & ~std::uint64_t{15}) | (std::uint64_t{1} << 63);
        static_assert(MuxClock::anchor_count <= 15);
        for (std::size_t i = 0; i < anchor_keys_.size(); ++i) anchor_keys_[i] = prefix | (i + 1);
        const auto packet = MuxClock::encode_anchor(anchor_keys_);
        std::size_t sent = 0;
        while (sent < packet.size() && Clock::now() < end) {
            const auto count = ::send(socket_.descriptor(), packet.data() + sent, packet.size() - sent,
                                      MSG_DONTWAIT | MSG_NOSIGNAL);
            if (count > 0) sent += static_cast<std::size_t>(count);
            else if (count < 0 && errno == EINTR) continue;
            else if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                pollfd fd{socket_.descriptor(), POLLOUT, 0};
                (void)::poll(&fd, 1, 1);
            } else return false;
        }
        return sent == packet.size();
    }

    static bool can_expire(const Slot& slot) {
        return slot.key && slot.due_ns && !slot.expired && !slot.cancelled && !slot.head_committed &&
               !(slot.finished && slot.status == 503);
    }

    bool cancel_execution(Slot& slot) {
        if (slot.native_response_owner) test_native_response_->revoke(*slot.native_response_owner);
        if (bounded_body() && slot.app) slot.app->revoke_ingress();
        return slot.id && dispatch_->cancel(slot.id);
    }

    void expire(Slot& slot) {
        slot.status = 504;
        slot.expired = true;
        slot.finished = true;
        slot.terminal = false;
        slot.response.reset();
        ++expired_;
        // Drop unsent calls before local cancellation. A call already
        // committed to the wire retains physical credit until its Return.
        discard_unsent_calls(slot);
        slot.out.clear();
        cancel_execution(slot);
    }

    bool expire_requests() {
        if (!timed()) return true;
        const auto now = MuxClock::now();
        if (!now) return false;
        for (auto& slot : slots_) {
            if (can_expire(slot) && *now >= slot.due_ns) expire(slot);
        }
        return true;
    }

    bool draining() const { return admitted_ == drain_after_; }
    bool has_slots() const { return std::ranges::any_of(slots_, [](const Slot& slot) { return slot.key.has_value(); }); }

    static nvm::ResourceAmounts worker_budget(std::size_t slots) {
        auto budget = nvm::ResourceBudget::unlimited();
        budget[static_cast<std::size_t>(nvm::RetainedResource::QueuedWork)] = slots;
        return budget;
    }

    static std::optional<Stop> stopped(MuxIo state) {
        if (state == MuxIo::Closed) return Stop::Disconnected;
        if (state == MuxIo::Protocol || state == MuxIo::Error) return Stop::Broken;
        return std::nullopt;
    }

    WorkerMuxSocket socket_;
    const std::shared_ptr<const nvr::Image> image_;
    std::vector<Slot> slots_;
    const std::size_t call_limit_, reply_bytes_, frame_payload_, drain_after_;
    const Profile profile_;
    const Deadlines deadlines_;
    const std::shared_ptr<NativeAppResponseGate> test_native_response_;
    const std::shared_ptr<RequestExecution::Dispatch> dispatch_;
    nvm::ReactorWakeup mailbox_;
    const nvm::ReactorWakeup::Publisher publisher_;
    const nvm::ReactorWakeup::Watch watch_;
    std::size_t admitted_ = 0, rejected_ = 0, cleaned_ = 0, wakeups_ = 0, expired_ = 0, out_pos_ = 0;
    std::uint64_t anchor_ = 0;
    MuxClock::Anchors anchor_keys_{};
    bool used_ = false;
};

} // namespace neura::server::worker

#endif // __linux__
