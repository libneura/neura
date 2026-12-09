// A bounded mutation fuzzer for the server's decoders of untrusted bytes: the
// worker wire frame decoder and Hello body (src/server/worker_wire.cpp), the
// Assign and Head bodies of the worker protocol (src/server/worker_messages.cpp)
// and the HTTP/1 request decoder (src/server/http_wire.cpp).
//
// Seeds are valid encodings: the project's own encoders where they exist
// (encode_header, encode_hello, encode_assign, encode_head), and hand-written
// requests for HTTP/1, which has no request encoder. Each input is a seed with
// one to four mutations: bit flips, byte edits, inserted, erased and duplicated
// ranges, edited length fields (a four-, two- or one-byte value overwritten by
// a boundary value, and for HTTP/1 a digit run replaced), truncation and a
// splice from another seed.
//
// A decoder must return: an error is a correct answer, a crash, an access out
// of bounds (in a sanitized build), an endless loop (CTest's timeout) and a
// broken invariant are findings. Invariants checked on what a decoder accepts:
// every length and slice lies within the input, a frame header re-encodes to
// the bytes it was decoded from, a decoded Hello, Assign or Head re-encodes to
// its input, header names and values obey the limits, and splitting the input
// into other pieces gives the same result.
//
// Usage: neura_server_decoder_fuzz run MODE [--seed N] [--iterations N] [--first N]
//        MODE: worker-wire | worker-messages | http1
// Every input is a pure function of the seed and its iteration number, so
// `--seed S --first I --iterations 1` repeats iteration I of a run. On a
// failure the program prints the seed, the iteration and the input in hex, and
// exits with status 1 (2 on a usage error).

#include "server/http_wire.hpp"
#include "server/worker_messages.hpp"
#include "server/worker_wire.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

namespace worker = neura::server::worker;
namespace http = neura::server::http;
using Bytes = std::vector<std::uint8_t>;

class Random {
public:
    explicit Random(std::uint64_t seed) : state_(seed) {}
    std::uint64_t next() {
        std::uint64_t z = (state_ += 0x9E3779B97F4A7C15ULL);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        return z ^ (z >> 31);
    }
    std::uint64_t below(std::uint64_t n) { return n == 0 ? 0 : next() % n; }
    bool chance(unsigned in) { return below(in) == 0; }

private:
    std::uint64_t state_;
};

// What the inputs reached, printed at the end so a run that only ever hits one
// rejection is visible.
struct Stats {
    std::uint64_t frames = 0, frame_rejections = 0, hellos = 0, assigns = 0, heads = 0;
    std::uint64_t http_complete = 0, http_rejected = 0, http_incomplete = 0, http_heads = 0, http_body_bytes = 0;
} stats;

struct Violation : std::runtime_error {
    using std::runtime_error::runtime_error;
};

void check(bool condition, const std::string& message) {
    if (!condition) throw Violation(message);
}

std::string hex(const Bytes& bytes) {
    static const char digits[] = "0123456789abcdef";
    std::string text;
    for (const auto byte : bytes) {
        text += digits[byte >> 4];
        text += digits[byte & 15];
    }
    return text;
}

Bytes to_bytes(std::string_view text) { return Bytes(text.begin(), text.end()); }

std::string_view as_text(const Bytes& bytes) {
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

// ---------------------------------------------------------------------------
// Mutation. Nothing before `lo` is touched, so a campaign can keep a valid
// HTTP/1 head and mutate only its body.

std::uint64_t interesting(Random& random, std::size_t size) {
    const std::uint64_t values[] = {0, 1, 2, 3, 0x7F, 0x80, 0xFF, 0x100, 0xFFFF, 0x10000, 0xFFFFF, 0x100000, 0x7FFFFFFF,
                                    0x80000000, 0xFFFFFFFE, 0xFFFFFFFF, 0xFFFFFFFFFFFFFFFFULL, size, size + 1,
                                    size == 0 ? 0 : size - 1, 0x4000000, 0x4000001, 0x10005, 0x10006};
    return random.chance(8) ? random.next() : values[random.below(sizeof values / sizeof *values)];
}

void mutate_bytes(Random& random, Bytes& bytes, const std::vector<Bytes>& seeds, std::size_t lo) {
    const auto count = 1 + random.below(4);
    for (std::uint64_t round = 0; round < count; ++round) {
        lo = std::min(lo, bytes.size());
        const auto span = bytes.size() - lo;
        const auto at = [&] { return lo + static_cast<std::size_t>(random.below(span)); };
        switch (random.below(10)) {
        case 0:
            if (span != 0) bytes[at()] ^= static_cast<std::uint8_t>(1U << random.below(8));
            break;
        case 1:
            if (span != 0) bytes[at()] = static_cast<std::uint8_t>(interesting(random, bytes.size()));
            break;
        case 2: { // insert
            const auto position = lo + static_cast<std::size_t>(random.below(span + 1));
            const auto n = 1 + random.below(8);
            for (std::uint64_t i = 0; i < n; ++i) {
                bytes.insert(bytes.begin() + static_cast<std::ptrdiff_t>(position), static_cast<std::uint8_t>(random.next()));
            }
            break;
        }
        case 3: // erase a range
            if (span != 0) {
                const auto position = at();
                const auto n = std::min<std::size_t>(1 + random.below(8), bytes.size() - position);
                bytes.erase(bytes.begin() + static_cast<std::ptrdiff_t>(position),
                            bytes.begin() + static_cast<std::ptrdiff_t>(position + n));
            }
            break;
        case 4: // duplicate a range
            if (span != 0) {
                const auto position = at();
                const auto n = std::min<std::size_t>(1 + random.below(16), bytes.size() - position);
                const Bytes piece(bytes.begin() + static_cast<std::ptrdiff_t>(position),
                                  bytes.begin() + static_cast<std::ptrdiff_t>(position + n));
                bytes.insert(bytes.begin() + static_cast<std::ptrdiff_t>(position + n), piece.begin(), piece.end());
            }
            break;
        case 5:
        case 6: { // length-field edit: a one-, two- or four-byte little-endian value
            if (span == 0) break;
            const std::size_t width = std::size_t{1} << random.below(3);
            const auto position = at();
            auto value = interesting(random, bytes.size());
            for (std::size_t i = 0; i < width && position + i < bytes.size(); ++i, value >>= 8) {
                bytes[position + i] = static_cast<std::uint8_t>(value);
            }
            break;
        }
        case 7: // truncate
            if (span != 0) bytes.resize(at());
            break;
        case 8: { // splice a piece of another seed
            const auto& other = seeds[random.below(seeds.size())];
            if (other.empty()) break;
            const auto from = static_cast<std::size_t>(random.below(other.size()));
            const auto n = std::min<std::size_t>(1 + random.below(24), other.size() - from);
            const auto position = lo + static_cast<std::size_t>(random.below(span + 1));
            bytes.insert(bytes.begin() + static_cast<std::ptrdiff_t>(position), other.begin() + static_cast<std::ptrdiff_t>(from),
                         other.begin() + static_cast<std::ptrdiff_t>(from + n));
            break;
        }
        default: // overwrite with a piece of another seed
            if (span != 0) {
                const auto& other = seeds[random.below(seeds.size())];
                if (other.empty()) break;
                const auto from = static_cast<std::size_t>(random.below(other.size()));
                const auto position = at();
                // The type is named: uint64_t and size_t are different types on macOS.
                const auto n = std::min<std::size_t>({other.size() - from, bytes.size() - position,
                                                      std::size_t{1} + static_cast<std::size_t>(random.below(16))});
                std::copy_n(other.begin() + static_cast<std::ptrdiff_t>(from), n, bytes.begin() + static_cast<std::ptrdiff_t>(position));
            }
            break;
        }
    }
}

// Replaces one run of decimal or hexadecimal digits at or after `lo`: the
// length and chunk-size fields of HTTP/1.
void mutate_digits(Random& random, Bytes& bytes, std::size_t lo) {
    std::vector<std::pair<std::size_t, std::size_t>> runs;
    for (std::size_t i = lo; i < bytes.size();) {
        if (std::isxdigit(bytes[i]) == 0) {
            ++i;
            continue;
        }
        std::size_t end = i;
        while (end < bytes.size() && std::isxdigit(bytes[end]) != 0) ++end;
        runs.emplace_back(i, end);
        i = end;
    }
    if (runs.empty()) return;
    const auto [begin, end] = runs[random.below(runs.size())];
    static const char* const texts[] = {"0", "00", "1", "9", "a", "ff", "FFFFFFFF", "100000", "100001", "fffffffffffffff",
                                        "ffffffffffffffff", "10000000000000000", "18446744073709551615",
                                        "18446744073709551616", "4294967296", "2147483648", "-1", "1048576", "1048577",
                                        "99999999999999999999999"};
    const std::string text = random.chance(4) ? std::to_string(random.next() % 100000) : texts[random.below(std::size(texts))];
    bytes.erase(bytes.begin() + static_cast<std::ptrdiff_t>(begin), bytes.begin() + static_cast<std::ptrdiff_t>(end));
    bytes.insert(bytes.begin() + static_cast<std::ptrdiff_t>(begin), text.begin(), text.end());
}

// ---------------------------------------------------------------------------
// Worker frames.

void append_frame(Bytes& out, worker::Direction direction, worker::FrameKind kind, const Bytes& body) {
    const auto header = worker::encode_header(direction, {kind, body.size()});
    check(header.error == worker::FrameError::None, "a seed frame did not encode");
    out.insert(out.end(), header.bytes.begin(), header.bytes.end());
    out.insert(out.end(), body.begin(), body.end());
}

worker::WorkerIdentity fuzz_identity() {
    worker::ImageDigest image{};
    for (std::size_t i = 0; i < image.size(); ++i) image[i] = static_cast<std::uint8_t>(i * 7 + 1);
    return worker::server_identity(image);
}

Bytes hello_body(worker::PeerRole role, const worker::WorkerIdentity& identity) {
    worker::Hello hello;
    hello.role = role;
    hello.identity = identity;
    auto encoded = worker::encode_hello(hello);
    check(encoded.error == worker::ProtocolError::None, "the seed Hello did not encode");
    return std::move(encoded.bytes);
}

neura::nvm::ServerRequest sample_request(unsigned variant) {
    neura::nvm::ServerRequest request;
    request.kind = variant == 3 ? neura::nvm::ServerRequest::startup_check : neura::nvm::ServerRequest::request;
    request.request_id = "req-0123456789abcdef";
    request.deadline = 1'800'000'000'000'000'000LL + variant;
    request.peer = "203.0.113.9";
    request.scheme = variant == 1 ? "https" : "http";
    request.method = variant == 2 ? "POST" : "GET";
    request.target = variant == 2 ? "/parts?id=7&q=a%20b" : "/";
    request.body_length = variant == 2 ? 11 : (variant == 1 ? -1 : 0);
    request.headers = {{"host", "example.test"}, {"user-agent", "fuzz/1"}};
    if (variant == 2) {
        request.headers.emplace_back("content-length", "11");
        request.headers.emplace_back("content-type", "text/plain; charset=utf-8");
    }
    if (variant == 4) {
        request.headers.clear();
        request.target.clear();
        request.method.clear();
    }
    return request;
}

worker::ResponseHead sample_head(unsigned variant) {
    worker::ResponseHead head;
    head.status = variant == 1 ? 404 : (variant == 2 ? 204 : 200);
    head.body_length = variant == 1 ? -1 : (variant == 2 ? 0 : 5);
    head.headers = {{"content-type", "text/plain"}};
    if (variant == 0) head.headers.emplace_back("cache-control", "no-store");
    if (variant == 3) head.headers.clear();
    return head;
}

struct FrameSeed {
    Bytes stream;
    worker::Direction direction;
};

std::vector<FrameSeed> frame_seeds() {
    using worker::Direction;
    using worker::FrameKind;
    const auto identity = fuzz_identity();
    std::vector<FrameSeed> seeds;
    Bytes host;
    append_frame(host, Direction::HostToWorker, FrameKind::Hello, hello_body(worker::PeerRole::Host, identity));
    append_frame(host, Direction::HostToWorker, FrameKind::Assign, worker::encode_assign(sample_request(2)));
    append_frame(host, Direction::HostToWorker, FrameKind::BodyChunk, to_bytes("hello world"));
    append_frame(host, Direction::HostToWorker, FrameKind::BodyEnd, {});
    append_frame(host, Direction::HostToWorker, FrameKind::Return, to_bytes("\x01\x02\x03"));
    append_frame(host, Direction::HostToWorker, FrameKind::Cancel, {});
    seeds.push_back({host, Direction::HostToWorker});
    Bytes peer;
    append_frame(peer, Direction::WorkerToHost, FrameKind::Hello, hello_body(worker::PeerRole::Worker, identity));
    append_frame(peer, Direction::WorkerToHost, FrameKind::Call, to_bytes("call-body"));
    append_frame(peer, Direction::WorkerToHost, FrameKind::Head, worker::encode_head(sample_head(0)));
    append_frame(peer, Direction::WorkerToHost, FrameKind::BodyChunk, to_bytes("12345"));
    append_frame(peer, Direction::WorkerToHost, FrameKind::BodyEnd, {});
    append_frame(peer, Direction::WorkerToHost, FrameKind::Done, {});
    seeds.push_back({peer, Direction::WorkerToHost});
    // A full exchange as the sequencer accepts it, one frame per direction in
    // turn, to reach the sequencer's later states.
    Bytes small;
    append_frame(small, Direction::HostToWorker, FrameKind::Assign, {});
    append_frame(small, Direction::HostToWorker, FrameKind::BodyChunk, Bytes(300, 0x61));
    seeds.push_back({small, Direction::HostToWorker});
    Bytes empty_frames;
    append_frame(empty_frames, Direction::WorkerToHost, FrameKind::Done, {});
    append_frame(empty_frames, Direction::WorkerToHost, FrameKind::BodyEnd, {});
    append_frame(empty_frames, Direction::WorkerToHost, FrameKind::Call, {});
    seeds.push_back({empty_frames, Direction::WorkerToHost});
    return seeds;
}

void check_hello_body(const Bytes& body) {
    const auto decoded = worker::decode_hello(body);
    if (decoded.error != worker::ProtocolError::None) return;
    ++stats.hellos;
    check(body.size() <= worker::max_hello_body_bytes, "an accepted Hello is over the maximum size");
    check(decoded.value.version == worker::protocol_version, "an accepted Hello has another version");
    check(decoded.value.identity.providers.size() <= worker::max_provider_versions, "an accepted Hello has too many providers");
    for (const auto& [name, version] : decoded.value.identity.providers) {
        check(!name.empty() && name.size() <= worker::max_provider_name_bytes, "an accepted Hello has a provider name out of limits");
        (void)version;
    }
    const auto encoded = worker::encode_hello(decoded.value);
    check(encoded.error == worker::ProtocolError::None && encoded.bytes == body, "an accepted Hello does not re-encode to its input");
}

void check_frame_stream(Random& random, const Bytes& stream, worker::Direction direction, const worker::FrameLimits& limits) {
    worker::ChannelSequence sequence(fuzz_identity(), limits);
    std::size_t position = 0;
    std::size_t steps = 0;
    const std::size_t max_steps = stream.size() * 3 + 64;
    for (;;) {
        worker::FrameDecoder decoder(direction, limits);
        Bytes raw;
        Bytes body;
        bool have_header = false;
        worker::FrameHeader header{};
        bool complete = false;
        bool stop = false;
        while (!complete && !stop) {
            check(++steps <= max_steps, "the frame decoder made no progress");
            const auto available = stream.size() - position;
            const auto piece = std::min<std::size_t>(available, random.chance(3) ? 1 : 1 + random.below(40));
            const std::span<const std::uint8_t> input(stream.data() + position, piece);
            const auto result = decoder.consume(input);
            check(result.consumed <= input.size(), "the frame decoder consumed past its input");
            if (result.event != worker::FrameEvent::BodyData) {
                check(result.body_data.empty(), "a frame event other than BodyData carries a body slice");
            }
            switch (result.event) {
            case worker::FrameEvent::NeedInput:
                check(result.consumed == input.size(), "NeedInput left bytes unconsumed");
                raw.insert(raw.end(), input.begin(), input.end());
                position += input.size();
                if (position == stream.size()) {
                    const auto finished = decoder.finish_input();
                    if (raw.empty()) {
                        check(finished.event == worker::FrameEvent::Closed, "finish_input between frames is not Closed");
                    } else {
                        check(finished.event == worker::FrameEvent::Rejected && finished.error != worker::FrameError::None,
                              "finish_input inside a frame is not a rejection");
                        check(finished.error == worker::FrameError::TruncatedHeader || finished.error == worker::FrameError::TruncatedBody ||
                                  finished.error == worker::FrameError::InvalidLength || finished.error == worker::FrameError::TooLarge ||
                                  finished.error == worker::FrameError::UnknownKind || finished.error == worker::FrameError::WrongDirection ||
                                  finished.error == worker::FrameError::UnexpectedBody,
                              "finish_input gave an unexpected error");
                        sequence.reject_frame(finished.error);
                    }
                    stop = true;
                }
                break;
            case worker::FrameEvent::HeaderReady: {
                check(!have_header, "HeaderReady twice for a frame");
                raw.insert(raw.end(), input.begin(), input.begin() + static_cast<std::ptrdiff_t>(result.consumed));
                position += result.consumed;
                header = decoder.header();
                have_header = true;
                check(raw.size() == worker::frame_header_bytes, "HeaderReady did not stop at the end of the header");
                const auto encoded = worker::encode_header(direction, header, limits);
                check(encoded.error == worker::FrameError::None, "an accepted frame header does not encode");
                check(Bytes(encoded.bytes.begin(), encoded.bytes.end()) == raw, "an accepted frame header does not re-encode to its bytes");
                check(header.body_bytes <= std::max(limits.wire_bytes(), worker::max_body_chunk_bytes), "a frame body is over the limit");
                if (header.kind == worker::FrameKind::BodyChunk) {
                    check(header.body_bytes <= worker::max_body_chunk_bytes, "a body chunk is over its limit");
                }
                if (header.kind == worker::FrameKind::BodyEnd || header.kind == worker::FrameKind::Done) {
                    check(header.body_bytes == 0, "an accepted BodyEnd or Done has a body");
                }
                break;
            }
            case worker::FrameEvent::BodyData:
                check(have_header, "body data before the header");
                check(!result.body_data.empty() && result.body_data.size() <= result.consumed &&
                          result.body_data.size() + body.size() <= header.body_bytes,
                      "a body slice is out of bounds");
                check(result.body_data.data() == input.data() + result.consumed - result.body_data.size(),
                      "a body slice is not the end of the consumed input");
                body.insert(body.end(), result.body_data.begin(), result.body_data.end());
                raw.insert(raw.end(), input.begin(), input.begin() + static_cast<std::ptrdiff_t>(result.consumed));
                position += result.consumed;
                break;
            case worker::FrameEvent::Complete:
                check(have_header && body.size() == header.body_bytes, "Complete before the whole body");
                check(result.consumed <= input.size(), "Complete consumed past its input");
                position += result.consumed;
                raw.insert(raw.end(), input.begin(), input.begin() + static_cast<std::ptrdiff_t>(result.consumed));
                complete = true;
                break;
            case worker::FrameEvent::Rejected:
                check(result.error != worker::FrameError::None && result.error != worker::FrameError::TruncatedBody &&
                          result.error != worker::FrameError::TruncatedHeader,
                      "a rejection without a cause");
                sequence.reject_frame(result.error);
                ++stats.frame_rejections;
                // A rejection is permanent.
                check(decoder.consume(input).event == worker::FrameEvent::Rejected, "a rejection did not stick");
                stop = true;
                break;
            case worker::FrameEvent::Closed: check(false, "consume returned Closed"); break;
            }
        }
        if (stop) return;
        check(raw.size() == worker::frame_header_bytes + body.size(), "a frame's bytes do not add up");
        // The body carried exactly the bytes after the header.
        check(Bytes(raw.begin() + worker::frame_header_bytes, raw.end()) == body, "the body slices differ from the input");
        ++stats.frames;
        if (header.kind == worker::FrameKind::Hello) check_hello_body(body);
        if (header.kind == worker::FrameKind::Assign) {
            if (const auto request = worker::decode_assign(body)) {
                check(worker::encode_assign(*request) == body, "an accepted Assign does not re-encode");
            }
        }
        if (header.kind == worker::FrameKind::Head) {
            if (const auto head = worker::decode_head(body)) check(worker::encode_head(*head) == body, "an accepted Head does not re-encode");
        }
        const auto before = sequence.failure();
        const auto failure = sequence.accept(direction, header, body);
        if (before.error != worker::ProtocolError::None) check(failure == before, "a sequencer failure is not permanent");
        if (position == stream.size()) {
            worker::FrameDecoder last(direction, limits);
            check(last.finish_input().event == worker::FrameEvent::Closed, "a decoder at the end of the stream is not Closed");
            return;
        }
    }
}

int run_worker_wire(std::uint64_t seed, std::uint64_t first, std::uint64_t iterations) {
    const auto seeds = frame_seeds();
    std::vector<Bytes> pool;
    for (const auto& s : seeds) pool.push_back(s.stream);
    for (std::uint64_t i = first; i < first + iterations; ++i) {
        Random random(seed * 0x100000001B3ULL + i);
        const auto& base = seeds[random.below(seeds.size())];
        Bytes input = base.stream;
        mutate_bytes(random, input, pool, 0);
        const auto direction = random.chance(4) ? (base.direction == worker::Direction::HostToWorker ? worker::Direction::WorkerToHost
                                                                                                    : worker::Direction::HostToWorker)
                                                : base.direction;
        const std::size_t sizes[] = {worker::default_frame_bytes, 64, 300, 70000};
        const worker::FrameLimits limits(sizes[random.below(std::size(sizes))]);
        try {
            check_frame_stream(random, input, direction, limits);
        } catch (const std::exception& error) {
            std::cerr << "FAIL worker-wire seed " << seed << " iteration " << i << ": " << error.what() << "\ninput(hex): " << hex(input)
                      << "\n";
            return 1;
        }
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Worker message bodies.

void check_messages(const Bytes& input) {
    check_hello_body(input);
    if (const auto request = worker::decode_assign(input)) {
        ++stats.assigns;
        check(request->kind == neura::nvm::ServerRequest::request || request->kind == neura::nvm::ServerRequest::startup_check,
              "an accepted Assign has an unknown kind");
        check(request->headers.size() <= input.size() / 8, "an accepted Assign has more headers than its bytes allow");
        std::size_t text = request->request_id.size() + request->peer.size() + request->scheme.size() + request->method.size() +
                           request->target.size();
        for (const auto& [name, value] : request->headers) text += name.size() + value.size();
        check(text <= input.size(), "the texts of an accepted Assign are longer than its input");
        check(worker::encode_assign(*request) == input, "an accepted Assign does not re-encode to its input");
        // Whatever the decoder produced, the encoder takes back and decodes to the same value.
        const auto again = worker::decode_assign(worker::encode_assign(*request));
        check(again && again->request_id == request->request_id && again->headers == request->headers &&
                  again->body_length == request->body_length && again->deadline == request->deadline,
              "an accepted Assign does not survive a second round trip");
    }
    if (const auto head = worker::decode_head(input)) {
        ++stats.heads;
        check(head->body_length >= -1, "an accepted Head has a body length below -1");
        check(head->headers.size() <= input.size() / 8, "an accepted Head has more headers than its bytes allow");
        std::size_t text = 0;
        for (const auto& [name, value] : head->headers) text += name.size() + value.size();
        check(text <= input.size(), "the texts of an accepted Head are longer than its input");
        check(worker::encode_head(*head) == input, "an accepted Head does not re-encode to its input");
    }
}

int run_worker_messages(std::uint64_t seed, std::uint64_t first, std::uint64_t iterations) {
    std::vector<Bytes> pool;
    const auto identity = fuzz_identity();
    pool.push_back(hello_body(worker::PeerRole::Host, identity));
    pool.push_back(hello_body(worker::PeerRole::Worker, identity));
    worker::WorkerIdentity wide;
    for (int i = 0; i < 40; ++i) wide.providers.emplace("p" + std::string(1 + i % 9, static_cast<char>('a' + i % 26)) + std::to_string(i), i);
    pool.push_back(hello_body(worker::PeerRole::Host, wide));
    for (unsigned variant = 0; variant < 5; ++variant) pool.push_back(worker::encode_assign(sample_request(variant)));
    for (unsigned variant = 0; variant < 4; ++variant) pool.push_back(worker::encode_head(sample_head(variant)));
    for (const auto& valid : pool) check_messages(valid); // The seeds must decode.
    for (std::uint64_t i = first; i < first + iterations; ++i) {
        Random random(seed * 0x100000001B3ULL + i);
        Bytes input = pool[random.below(pool.size())];
        mutate_bytes(random, input, pool, 0);
        try {
            check_messages(input);
        } catch (const std::exception& error) {
            std::cerr << "FAIL worker-messages seed " << seed << " iteration " << i << ": " << error.what()
                      << "\ninput(hex): " << hex(input) << "\n";
            return 1;
        }
    }
    return 0;
}

// ---------------------------------------------------------------------------
// HTTP/1 requests.

struct HttpOutcome {
    http::ReadEvent event = http::ReadEvent::NeedInput;
    int status = 0;
    std::size_t consumed = 0;
    std::size_t head_consumed = 0;
    std::string body;
    bool head_ready = false;
    http::RequestHead head;
};

bool token_char(char ch) {
    return std::isalnum(static_cast<unsigned char>(ch)) != 0 || std::strchr("!#$%&'*+-.^_`|~", ch) != nullptr;
}

void check_head(const http::RequestHead& head, const http::RequestLimits& limits, std::size_t head_consumed) {
    check(head_consumed <= limits.head_bytes, "the head is longer than the head limit");
    check(!head.method.empty() && std::ranges::all_of(head.method, token_char), "an accepted method is not a token");
    check(!head.target.empty() && (head.target[0] == '/' || head.target == "*"), "an accepted target is neither origin-form nor *");
    check(std::ranges::none_of(head.target, [](char ch) { return static_cast<unsigned char>(ch) <= 0x20 || ch == 0x7F; }),
          "an accepted target has a control character or a space");
    check(head.headers.size() <= 100, "an accepted head has more than 100 fields");
    std::size_t hosts = 0;
    std::size_t lengths = 0;
    for (const auto& field : head.headers) {
        check(!field.name.empty() && std::ranges::all_of(field.name, token_char), "an accepted field name is not a token");
        check(std::ranges::none_of(field.name, [](char ch) { return ch >= 'A' && ch <= 'Z'; }), "an accepted field name is not lowercase");
        check(std::ranges::none_of(field.value, [](char ch) { return ch == '\r' || ch == '\n' || ch == '\0'; }),
              "an accepted field value has CR, LF or NUL");
        check(field.name.size() + field.value.size() <= limits.head_bytes, "a field is longer than the head limit");
        hosts += field.name == "host";
        lengths += field.name == "content-length";
    }
    check(hosts == 1, "an accepted head does not have exactly one host field");
    check(lengths <= 1, "an accepted head has equal content-length fields that were not merged");
    if (head.framing == http::BodyFraming::ContentLength) {
        check(lengths == 1, "ContentLength framing without a content-length field");
        check(head.content_length <= limits.body_bytes, "an accepted content length is over the body limit");
        for (const auto& field : head.headers) {
            if (field.name == "content-length") {
                check(field.value == std::to_string(head.content_length) || field.value.find_first_not_of("0123456789") == std::string::npos,
                      "the canonical content-length is not a digit string");
            }
        }
    } else {
        check(lengths == 0, "a content-length field without ContentLength framing");
    }
    if (head.framing == http::BodyFraming::None) check(!head.expect_continue, "expect-continue on a head without a body");
}

HttpOutcome run_http(const Bytes& input, const http::RequestLimits& limits, Random* splits) {
    HttpOutcome out;
    http::RequestDecoder decoder(limits);
    const std::string_view all = as_text(input);
    std::size_t position = 0;
    std::size_t steps = 0;
    const std::size_t max_steps = input.size() * 2 + 64;
    bool finished = false;
    for (;;) {
        check(++steps <= max_steps, "the HTTP decoder made no progress");
        std::size_t piece = all.size() - position;
        if (splits != nullptr) piece = std::min<std::size_t>(piece, splits->chance(3) ? 1 : 1 + splits->below(64));
        const auto view = all.substr(position, piece);
        const auto result = decoder.consume(view);
        check(result.consumed <= view.size(), "the HTTP decoder consumed past its input");
        const bool body_event = result.event == http::ReadEvent::BodyData;
        check(body_event == !result.body_data.empty(), "body data and BodyData disagree");
        if (body_event) {
            check(out.head_ready, "body data before the head");
            check(result.body_data.size() <= result.consumed && result.body_data.data() == view.data() + result.consumed - result.body_data.size(),
                  "a body slice does not end at the consumed input");
            out.body.append(result.body_data);
        }
        position += result.consumed;
        out.consumed = position;
        out.event = result.event;
        out.status = result.status;
        switch (result.event) {
        case http::ReadEvent::HeadReady:
            check(!out.head_ready, "HeadReady twice");
            out.head_ready = true;
            out.head = decoder.head();
            out.head_consumed = position;
            check_head(out.head, limits, position);
            break;
        case http::ReadEvent::BodyData: break;
        case http::ReadEvent::NeedInput:
            check(result.consumed == view.size(), "NeedInput left bytes unconsumed");
            if (position == all.size()) {
                if (finished) check(false, "NeedInput after the end of input");
                const auto end = decoder.finish_input();
                check(end.consumed == 0 && end.body_data.empty(), "finish_input consumed bytes");
                out.event = end.event;
                out.status = end.status;
                check(end.event == http::ReadEvent::Closed || end.event == http::ReadEvent::Incomplete ||
                          end.event == http::ReadEvent::Rejected || end.event == http::ReadEvent::Complete,
                      "finish_input gave an unexpected event");
                check((end.event == http::ReadEvent::Closed) == all.empty() || end.event != http::ReadEvent::Closed,
                      "Closed for an input that started a request");
                finished = true;
                goto done;
            }
            break;
        case http::ReadEvent::Rejected:
            check(result.status >= 400 && result.status < 600, "a rejection without an error status");
            check(decoder.consume(all.substr(position)).event == http::ReadEvent::Rejected, "a rejection did not stick");
            goto done;
        case http::ReadEvent::Complete: goto done;
        case http::ReadEvent::Closed:
        case http::ReadEvent::Incomplete: check(false, "consume returned Closed or Incomplete"); break;
        }
    }
done:
    if (out.event == http::ReadEvent::Complete) {
        check(out.head_ready, "Complete without a head");
        switch (out.head.framing) {
        case http::BodyFraming::None: check(out.body.empty(), "a body for a head without one"); break;
        case http::BodyFraming::ContentLength:
            check(out.body.size() == out.head.content_length, "the body length differs from the content length");
            break;
        case http::BodyFraming::Chunked: check(out.body.size() <= limits.body_bytes, "a chunked body is over the body limit"); break;
        }
    }
    if (out.event == http::ReadEvent::Incomplete || out.event == http::ReadEvent::Closed) {
        check(out.event != http::ReadEvent::Closed || out.consumed == 0, "Closed after consuming a request");
    }
    stats.http_heads += out.head_ready;
    stats.http_body_bytes += out.body.size();
    stats.http_complete += out.event == http::ReadEvent::Complete;
    stats.http_rejected += out.event == http::ReadEvent::Rejected;
    stats.http_incomplete += out.event == http::ReadEvent::Incomplete;
    return out;
}

bool same_head(const http::RequestHead& a, const http::RequestHead& b) {
    if (a.method != b.method || a.target != b.target || a.framing != b.framing || a.content_length != b.content_length ||
        a.expect_continue != b.expect_continue || a.connection_close != b.connection_close || a.headers.size() != b.headers.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.headers.size(); ++i) {
        if (a.headers[i].name != b.headers[i].name || a.headers[i].value != b.headers[i].value) return false;
    }
    return true;
}

void check_http(Random& random, const Bytes& input, const http::RequestLimits& limits) {
    const auto split = run_http(input, limits, &random);
    const auto whole = run_http(input, limits, nullptr);
    check(split.event == whole.event && split.status == whole.status && split.consumed == whole.consumed && split.body == whole.body &&
              split.head_ready == whole.head_ready && (!split.head_ready || same_head(split.head, whole.head)),
          "splitting the input changed the outcome");
}

std::vector<Bytes> http_seeds() {
    const std::string_view texts[] = {
        "GET /parts/7?query=hello%20world HTTP/1.1\r\nHost: example.test\r\nUser-Agent: fuzz\r\nAccept: */*\r\n\r\n",
        "POST /parts HTTP/1.1\r\nHost: example.test\r\nContent-Type: text/plain\r\nContent-Length: 11\r\n\r\nhello world",
        "POST /parts HTTP/1.1\r\nHost: example.test\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n6;name=value\r\n world\r\n0\r\n\r\n",
        "POST /parts HTTP/1.1\r\nHost: example.test\r\nTransfer-Encoding: chunked\r\nTrailer: x-sum\r\n\r\n"
        "a\r\n0123456789\r\n10;ext=\"q\\\"s\"\r\nabcdefghijklmnop\r\n0\r\nX-Sum: 42\r\nX-Other: y\r\n\r\n",
        "PUT /a/b HTTP/1.1\r\nHost: example.test\r\nContent-Length: 3, 3\r\nExpect: 100-continue\r\nConnection: close\r\n\r\nabc",
        "OPTIONS * HTTP/1.1\r\nHost: example.test:8080\r\n\r\n",
        "GET http://example.test/abs?x=1 HTTP/1.1\r\nHost: example.test\r\nCookie: a=b; c=d\r\n\r\n",
        "DELETE /x HTTP/1.1\r\nhost: [::1]:80\r\nX-Long: aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\r\nContent-Length: 0\r\n\r\n",
        "PATCH /p HTTP/1.1\r\nHost: example.test\r\nContent-Length: 4\r\n\r\nabcdGET /next HTTP/1.1\r\nHost: example.test\r\n\r\n",
    };
    std::vector<Bytes> seeds;
    for (const auto text : texts) seeds.push_back(to_bytes(text));
    return seeds;
}

int run_http1(std::uint64_t seed, std::uint64_t first, std::uint64_t iterations) {
    const auto seeds = http_seeds();
    for (const auto& valid : seeds) {
        Random random(1);
        const auto outcome = run_http(valid, {}, &random);
        if (outcome.event != http::ReadEvent::Complete) {
            std::cerr << "FAIL http1: a seed is not accepted: " << hex(valid) << "\n";
            return 1;
        }
    }
    for (std::uint64_t i = first; i < first + iterations; ++i) {
        Random random(seed * 0x100000001B3ULL + i);
        Bytes input = seeds[random.below(seeds.size())];
        // Half the inputs keep the head and mutate what follows it: the body
        // and chunked paths.
        std::size_t lo = 0;
        if (random.chance(2)) {
            const auto text = as_text(input);
            const auto end = text.find("\r\n\r\n");
            if (end != std::string_view::npos) lo = end + 4;
        }
        mutate_bytes(random, input, seeds, lo);
        if (random.chance(3)) mutate_digits(random, input, lo);
        http::RequestLimits limits;
        if (random.chance(3)) {
            limits.head_bytes = 16 + random.below(200);
            limits.body_bytes = random.below(40);
        }
        try {
            check_http(random, input, limits);
        } catch (const std::exception& error) {
            std::cerr << "FAIL http1 seed " << seed << " iteration " << i << " (head limit " << limits.head_bytes << ", body limit "
                      << limits.body_bytes << "): " << error.what() << "\ninput(hex): " << hex(input) << "\n";
            return 1;
        }
    }
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 3 || std::string(argv[1]) != "run") {
        std::cerr << "usage: neura_server_decoder_fuzz run worker-wire|worker-messages|http1 [--seed N] [--iterations N] [--first N]\n";
        return 2;
    }
    const std::string mode = argv[2];
    std::uint64_t seed = 1;
    std::uint64_t iterations = 1000;
    std::uint64_t first = 0;
    for (int i = 3; i < argc; ++i) {
        const std::string option = argv[i];
        if (i + 1 >= argc) {
            std::cerr << "missing value for " << option << '\n';
            return 2;
        }
        if (option == "--seed") seed = std::strtoull(argv[++i], nullptr, 10);
        else if (option == "--iterations") iterations = std::strtoull(argv[++i], nullptr, 10);
        else if (option == "--first") first = std::strtoull(argv[++i], nullptr, 10);
        else {
            std::cerr << "unknown option " << option << '\n';
            return 2;
        }
    }
    try {
        int status = 2;
        if (mode == "worker-wire") status = run_worker_wire(seed, first, iterations);
        else if (mode == "worker-messages") status = run_worker_messages(seed, first, iterations);
        else if (mode == "http1") status = run_http1(seed, first, iterations);
        else std::cerr << "unknown mode " << mode << '\n';
        if (status == 0) {
            std::cout << mode << ": " << iterations << " inputs from seed " << seed << " ok; reached " << stats.frames << " frames, "
                      << stats.frame_rejections << " frame rejections, " << stats.hellos << " Hellos, " << stats.assigns << " Assigns, "
                      << stats.heads << " Heads, " << stats.http_heads << " HTTP heads, " << stats.http_complete << " complete, "
                      << stats.http_rejected << " rejected, " << stats.http_incomplete << " incomplete, " << stats.http_body_bytes
                      << " body bytes\n";
        }
        return status;
    } catch (const std::exception& error) {
        std::cerr << "FAIL " << mode << ": " << error.what() << '\n';
        return 1;
    }
}
