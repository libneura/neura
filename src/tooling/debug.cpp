#include "debug.hpp"
#include "neura-ir/lifetime.hpp"

#include "json.hpp"
#include "protocol.hpp"
#include "test_protocol.hpp"
#include "backend/converter.hpp"
#include "cli/source_loader.hpp"
#include "lexer/lexer.hpp"
#include "neura-ir/any.hpp"
#include "neura-ir/attributes.hpp"
#include "neura-ir/inline_limit.hpp"
#include "neura-ir/reference_storage.hpp"
#include "neura-ir/specialize.hpp"
#include "neura-ir/storage.hpp"
#include "neura-ir/verifier.hpp"
#include "nvm/http_fetch_provider.hpp"
#include "nvm/driver.hpp"
#include "nvm/machine.hpp"
#include "nvm/app_services.hpp"
#include "nvm/secret_services.hpp"
#include "nvm/providers.hpp"
#include "nvr/format.hpp"
#include "nvr/names.hpp"
#include "nvr/records.hpp"
#include "runner/runner.hpp"
#include "util/line_endings.hpp"
#include "util/sha256.hpp"
#include "util/source_map.hpp"

#include <cstdio>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <tuple>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#include "platform/environment.hpp"
#include "platform/error.hpp"
#include "platform/windows.hpp"

#include <fcntl.h>
#include <io.h>
#include <iostream>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace neura::tooling {
namespace {
namespace fs = std::filesystem;

std::string path_key(const fs::path& path, const fs::path& base = fs::current_path()) {
    std::error_code error;
    auto absolute = path.is_absolute() ? path : base / path;
    auto result = fs::weakly_canonical(absolute, error);
#ifdef _WIN32
    // One drive-letter case, the uppercase of a canonical path and so of the
    // compiler's file names: a client may send c:\a for C:/a.
    auto key = (error ? absolute.lexically_normal() : result).generic_string();
    if (key.size() >= 2 && key[1] == ':' && key[0] >= 'a' && key[0] <= 'z')
        key[0] = static_cast<char>(key[0] - 'a' + 'A');
    return key;
#else
    return (error ? absolute.lexically_normal() : result).generic_string();
#endif
}

std::string read_text(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("cannot read " + path.string());
    return {std::istreambuf_iterator<char>(input), {}};
}

// Whether the file at `path` no longer holds `compiled`, the text the
// compiler read from it. The compiler reads CR LF line endings as LF (W08),
// so a file that differs from it only in those is unchanged.
bool changed_since_compilation(const fs::path& path, const SourceFile& compiled) {
    return util::normalize_crlf(read_text(path)) != compiled.text();
}

// A character's display: the character in quotes, as a literal writes it,
// escaped where nvr::character_literal escapes it, `'\u{202E}' U+202E`,
// and its code point. The value is a Unicode scalar value (lowering lets no
// other value be a `char`); any other word shows as its code point alone.
std::string character_text(std::uint32_t code) {
    char point[16];
    std::snprintf(point, sizeof point, "U+%04X", static_cast<unsigned>(code));
    const auto literal = nvr::character_literal(code);
    return literal ? *literal + " " + point : std::string(point) + " <not a scalar value>";
}

// The SHA-256 a source reports in DAP Source.checksums. It describes the
// file at the source's path as the client sees it: the hash of its bytes on
// disk, CR LF line endings included, when they still hold the compiled text.
// When the file cannot be read or has changed since compilation, it is the
// hash of the compiled text, which the "source" request returns.
std::string source_checksum(const SourceFile& compiled) {
    std::error_code error;
    const fs::path path(compiled.name());
    if (fs::is_regular_file(path, error)) {
        std::ifstream input(path, std::ios::binary);
        std::string bytes{std::istreambuf_iterator<char>(input), {}};
        if (input && !input.bad() && util::normalize_crlf(bytes) == compiled.text()) return util::sha256_hex(bytes);
    }
    return util::sha256_hex(compiled.text());
}

// SMAP columns count Unicode scalar values. DAP columns count UTF-16 code
// units, as the editor does. CRLF and other line endings are handled by the
// same SourceFile implementation as the compiler.
std::size_t utf16_column(std::string_view line, std::size_t scalar_column) {
    std::size_t scalars = 1, units = 1;
    for (std::size_t i = 0; i < line.size() && scalars < scalar_column; ++scalars) {
        const auto c = static_cast<unsigned char>(line[i]);
        const auto count = c < 0x80 ? 1U : c < 0xe0 ? 2U : c < 0xf0 ? 3U : 4U;
        units += count == 4 ? 2 : 1;
        i += std::min<std::size_t>(count, line.size() - i);
    }
    return units;
}

struct Source {
    std::string path;
    std::shared_ptr<const SourceFile> snapshot;
    int reference = 0;
    // See source_checksum.
    std::string checksum;
};

struct Breakpoint {
    int id = 0;
    int line = 0;
    int column = 1;
    bool verified = false;
    std::string path;
    std::string condition;
    std::string hit_condition;
    std::string log_message;
    std::uint64_t hits = 0;
    std::string message;
};

class Adapter;

class EventSink final : public nvm::ConsoleSink {
public:
    EventSink(Adapter& adapter, std::string category) : adapter_(adapter), category_(std::move(category)) {}
    bool write(std::string_view bytes) override;
private:
    Adapter& adapter_;
    std::string category_;
};

class ProgramInput {
public:
    ProgramInput() {
#ifndef _WIN32
        int descriptors[2];
        if (::pipe(descriptors) != 0) throw std::runtime_error("cannot open debuggee input pipe");
        read_ = descriptors[0]; write_ = descriptors[1];
        ::fcntl(read_, F_SETFD, FD_CLOEXEC);
        ::fcntl(write_, F_SETFD, FD_CLOEXEC);
        ::fcntl(write_, F_SETFL, ::fcntl(write_, F_GETFL) | O_NONBLOCK);
#else
        // An anonymous pipe that no child inherits, with the 64 KiB of a
        // Linux pipe. The program reads its end through a C runtime
        // descriptor, as it reads standard input; the write end does not wait
        // (PIPE_NOWAIT), so a write that does not fit fails at once.
        HANDLE read = nullptr;
        HANDLE write = nullptr;
        if (!::CreatePipe(&read, &write, nullptr, 64 * 1024))
            throw std::runtime_error("cannot open debuggee input pipe: " + platform::error_message(platform::last_error()));
        DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
        if (!::SetNamedPipeHandleState(write, &mode, nullptr, nullptr)) {
            const auto error = platform::last_error();
            ::CloseHandle(read);
            ::CloseHandle(write);
            throw std::runtime_error("cannot open debuggee input pipe: " + platform::error_message(error));
        }
        read_ = ::_open_osfhandle(reinterpret_cast<std::intptr_t>(read), _O_RDONLY | _O_BINARY);
        if (read_ < 0) {
            ::CloseHandle(read);
            ::CloseHandle(write);
            throw std::runtime_error("cannot open debuggee input pipe");
        }
        write_ = write;
#endif
    }
    ~ProgramInput() {
        close_input();
#ifndef _WIN32
        if (read_ >= 0) ::close(read_);
#else
        if (read_ >= 0) ::_close(read_);
#endif
    }
    int descriptor() const { return read_; }
    void write(std::string_view bytes) {
#ifndef _WIN32
        if (write_ < 0) throw std::runtime_error("program input is closed");
        // A bounded nonblocking write lets the protocol continue to process
        // pause/disconnect while a program has stopped consuming input.
        if (bytes.size() > 4096) throw std::runtime_error("send input in chunks of at most 4096 bytes");
        const auto written = ::write(write_, bytes.data(), bytes.size());
        if (written < 0 || static_cast<std::size_t>(written) != bytes.size())
            throw std::runtime_error("program input buffer is full");
#else
        if (!write_) throw std::runtime_error("program input is closed");
        if (bytes.size() > 4096) throw std::runtime_error("send input in chunks of at most 4096 bytes");
        DWORD written = 0;
        if (!::WriteFile(write_, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) ||
            written != bytes.size())
            throw std::runtime_error("program input buffer is full");
#endif
    }
    void close_input() {
#ifndef _WIN32
        if (write_ >= 0) { ::close(write_); write_ = -1; }
#else
        if (write_) { ::CloseHandle(write_); write_ = nullptr; }
#endif
    }
private:
    int read_ = -1;
#ifdef _WIN32
    HANDLE write_ = nullptr;
#else
    int write_ = -1;
#endif
};

struct InspectedMember;

struct InspectedValue {
    nvm::DebugValue raw;
    bool any = false;
    // The elements of a tuple written in a debug expression, which an
    // index reads.
    std::vector<InspectedValue> elements{};
    // A `char`: a uint32 code point whose word the NAME section marks, or a
    // character literal of an expression. It shows as the character.
    bool character = false;
    // An array or list whose elements, nested or not, are `char` ("*"), or
    // tuples whose words at these positions are ("0,2"); empty otherwise.
    std::string characters{};
    // The type as the source writes it, when the image's words alone do not
    // give it (an optional: `T?`).
    std::string type{};
    // The parts of a folded value that has several words, shown as its
    // children.
    std::vector<InspectedMember> members;
    // A record read through its descriptor, or a present `T?` of one:
    // `members` are its components, which a watch reads by name.
    bool record = false;
};

// Define the recursive member only after its stored value is complete.
struct InspectedMember {
    std::string first;
    InspectedValue second;
};

using DebugWords = std::span<const nvm::DebugValue>;
using WordNames = std::span<const std::string>;
constexpr std::string_view any_marker = ".$any.tag";
constexpr std::string_view char_marker = nvr::char_name_marker;
constexpr std::string_view chars_marker = nvr::char_elements_marker;
// The first word of a value of the library's Optional enum is named
// `<name>.$optional.tag` and the words of its present value
// `<name>.Some.0...`: one `T?` is one variable (docs/runtime/NVR.md, Names).
constexpr std::string_view optional_marker = ".$optional.tag";

// Where a word's name has the marker of a collection of characters, and
// what it marks: "*" for characters, or the char words of a tuple.
std::optional<std::pair<std::size_t, std::string>> characters_marked(std::string_view name) {
    const auto at = name.find(chars_marker);
    if (at == std::string_view::npos || at == 0) return std::nullopt;
    const auto rest = name.substr(at + chars_marker.size());
    if (rest.empty()) return std::pair{at, std::string("*")};
    if (rest.size() < 2 || rest.front() != '@') return std::nullopt;
    return std::pair{at, std::string(rest.substr(1))};
}

// The character a code point names, as an InspectedValue of type char.
InspectedValue character_value(nvm::DebugValue raw) {
    raw.text = character_text(static_cast<std::uint32_t>(raw.bits));
    return {std::move(raw), false, {}, true};
}

class Adapter {
public:
    Adapter(std::istream& input, std::ostream& output, fs::path executable)
        : input_(input), output_(output), executable_(std::move(executable)) {}
    ~Adapter() { terminate(); }
    int run();
    void event(std::string_view name, Json body = Json::Object{}) {
        write_message(output_, Json{{"seq", sequence_.fetch_add(1)}, {"type", "event"},
                                    {"event", name}, {"body", std::move(body)}});
    }
private:
    struct FrameRef { std::size_t thread; std::size_t frame; };
    struct Variables {
        enum class Kind { Locals, Globals, Children, Members } kind = Kind::Locals;
        FrameRef frame{};
        nvm::DebugValue value;
        // The value is an array or list of characters (InspectedValue).
        std::string characters{};
        std::vector<InspectedMember> members{};
    };
    enum class Step { Continue, Into, Over, Out };

    std::istream& input_;
    std::ostream& output_;
    fs::path executable_;
    std::atomic<int> sequence_{1};
    std::mutex mutex_;
    std::condition_variable condition_;
    std::thread worker_;
    std::atomic<bool> terminate_{false};
    std::atomic<bool> pause_{false};
    bool launched_ = false;
    bool configured_ = false;
    bool stopped_ = false;
    bool stop_on_entry_ = false;
    std::atomic<bool> trap_stops_{true};
    Step step_ = Step::Continue;
    nvm::DebugPosition step_origin_;
    std::string step_location_;
    nvm::DebugPosition current_position_;
    nvm::DebugSnapshot snapshot_;
    std::optional<nvm::Trap> trap_;
    // The line each active frame, by task and depth, is visiting, and the
    // blocks of that line it has run in this visit. Written by the
    // execution thread; read by requests only while the program is stopped.
    struct FrameVisit {
        std::uint32_t function = nvr::absent;
        std::string location;
        std::set<std::uint32_t> blocks;
        // The frame's last block that has a source position, which a frame
        // stopped in a block without one is shown at.
        std::uint32_t located = nvr::absent;
        // When the frame's last visit of each line began, counted in visits
        // of this frame, and the visit in which each block last ran.
        std::uint64_t visits = 0;
        std::map<std::string, std::uint64_t> began;
        std::map<std::uint64_t, std::string> lines;
        std::map<std::uint32_t, std::uint64_t> ran;
        // After a select's or a scope's wait: the visit that began the
        // statement, the wait's block, and the lines the statement ran on
        // since then, which continue it (see execute).
        std::uint64_t since = 0;
        std::uint32_t waiting = nvr::absent;
        std::set<std::string> continuing;
    };
    std::map<std::pair<std::uint64_t, std::size_t>, FrameVisit> visits_;
    std::unique_ptr<nvm::Execution> execution_;
    std::unique_ptr<ProgramInput> program_input_;
    std::optional<nvr::Image> image_;
    std::optional<nvr::Names> names_;
    // The OPTN records that say a declaration may be nil, by kind, index and
    // sub: a one-word `C?`.
    std::set<std::tuple<std::uint8_t, std::uint32_t, std::uint32_t>> optional_declarations_;
    // The fields read through a getter, as `Layout.field` with the layout
    // named as the image's NAME section names it, from the lowered program
    // of a source launch.
    std::set<std::string> getters_;
    // The image's record of fields read through a getter (its GETR section).
    std::set<nvr::FieldWord> getter_reads_;
    // The image's record descriptors (its RECD section), and each
    // placement by place, owner and the index of its first listed word (a
    // `T?`'s tag word).
    std::optional<nvr::RecordDescriptors> records_;
    std::map<std::tuple<nvr::RecordPlace, std::uint32_t, std::size_t>, nvr::RecordPlacement> record_places_;
    const nvr::RecordPlacement* record_at(nvr::RecordPlace place, std::uint32_t owner, std::size_t first) const {
        const auto found = record_places_.find({place, owner, first});
        return found == record_places_.end() ? nullptr : &found->second;
    }
    // The lowest index a placement names and one past the highest.
    static std::pair<std::size_t, std::size_t> record_span(const nvr::RecordPlacement& placement) {
        const auto [low, high] = std::ranges::minmax(placement.words);
        return {low, std::size_t{high} + 1};
    }
    // The words a placement names, in its order, from `raw`, the place's
    // words from index `base`; nothing when one lies outside `raw`.
    static std::optional<std::vector<nvm::DebugValue>> record_words(DebugWords raw, const nvr::RecordPlacement& placement,
                                                                    std::size_t base = 0) {
        std::vector<nvm::DebugValue> words;
        for (const auto at : placement.words) {
            if (at < base || at - base >= raw.size()) return std::nullopt;
            words.push_back(raw[at - base]);
        }
        return words;
    }
    // The record of `words`, in its descriptor's word order after the tag
    // word of a `T?`, as its descriptor gives it, or nil for an absent `T?`.
    // `characters` marks the words, in the order of `words`, that hold a
    // `char` (NVR 1.18 names them), which show as characters.
    InspectedValue record_value(DebugWords words, std::uint32_t record, bool optional,
                                const std::vector<bool>& characters = {}) const;
    // The words of `placement` that the names of the place mark as `char`.
    std::vector<bool> record_characters(WordNames names, const nvr::RecordPlacement& placement) const;
    // The record that `element`, an element of an array or list, holds
    // inline, through its element placement; nothing for any other value.
    // `characters` is the collection's marker of its elements' char words.
    std::optional<InspectedValue> element_record(const nvm::DebugValue& element,
                                                 const std::string& characters = {}) const;
    fs::path cwd_;
    std::map<std::string, Source> sources_;
    std::map<std::pair<std::uint32_t, std::uint32_t>, const nvr::SourceLocation*> locations_;
    std::map<std::string, std::vector<Breakpoint>> breakpoints_;
    int breakpoint_sequence_ = 1;
    int source_sequence_ = 1;
    int reference_sequence_ = 1;
    std::map<int, FrameRef> frames_;
    std::map<int, Variables> variables_;
    Json launch_arguments_;
    nvm::Capabilities capabilities_;

    void response(const Json& request, Json body = Json::Object{}, std::string error = {}) {
        Json message{{"seq", sequence_.fetch_add(1)}, {"type", "response"},
                     {"request_seq", request["seq"]}, {"success", error.empty()},
                     {"command", request["command"]}};
        if (error.empty()) message["body"] = std::move(body);
        else message["message"] = std::move(error);
        write_message(output_, message);
    }
    void handle(const Json& request);
    void launch(const Json& arguments);
    void execute();
    void terminate();
    void stopped(std::string reason, const nvm::DebugPosition& position, std::string description = {},
                 std::vector<int> breakpoint_ids = {});
    bool should_stop(const nvm::DebugPosition& position, bool visit = true);
    std::string location_key(const nvm::DebugPosition& position) const;
    const nvr::SourceLocation* location(std::uint32_t function, std::uint32_t block) const;
    std::string trap_text(const nvm::Trap& trap) const;
    Json source(const nvr::SourceLocation& location) const;
    std::string function_name(std::uint32_t function) const;
    std::string type_name(const nvm::DebugValue& value) const;
    std::string image_type_name(std::uint32_t index, unsigned depth) const;
    nvm::DebugValue policy_value(const nvm::DebugValue& value, const nvm::DebugValue* policy,
                                 std::string_view name, std::string_view policy_name) const;
    template <typename TypeAt>
    std::size_t any_width(WordNames names, std::size_t size, TypeAt type_at) const;
    template <typename TypeAt>
    std::size_t optional_width(WordNames names, std::size_t size, TypeAt type_at) const;
    template <typename TypeAt>
    std::size_t group_width(WordNames names, std::size_t size, TypeAt type_at) const;
    InspectedValue inspect_optional(DebugWords words, WordNames names, std::size_t width) const;
    std::string type_text(const InspectedValue& value) const;
    bool declared_optional(nvr::NullableKind kind, std::uint32_t index, std::uint32_t sub) const {
        return optional_declarations_.contains({static_cast<std::uint8_t>(kind), index, sub});
    }
    template <typename TypeAt, typename Visit>
    void bindings(WordNames names, std::size_t size, TypeAt type_at, Visit visit) const;
    InspectedValue inspect(DebugWords words, WordNames names, std::size_t width = 0) const;
    // A tuple element of an array or list, which the runtime shows as the
    // text of its words, `(112, 2)`: the words that NAME marks as `char`
    // show as characters. Only a tuple of numbers is read back, whose text
    // splits at its commas.
    nvm::DebugValue tuple_with_characters(nvm::DebugValue raw, std::string_view positions) const {
        const auto layout = image_->types[raw.type].reference;
        if (layout >= image_->layouts.size()) return raw;
        const auto& fields = image_->layouts[layout].fields;
        std::vector<bool> marks(fields.size());
        for (std::string_view rest = positions; !rest.empty();) {
            const auto comma = rest.find(',');
            const auto part = rest.substr(0, comma);
            std::size_t position = 0;
            const auto [end, error] = std::from_chars(part.data(), part.data() + part.size(), position);
            if (error != std::errc{} || end != part.data() + part.size() || position >= marks.size()) return raw;
            marks[position] = true;
            rest = comma == std::string_view::npos ? std::string_view{} : rest.substr(comma + 1);
        }
        const bool numbers = std::ranges::all_of(fields, [&](std::uint32_t field) {
            if (field >= image_->types.size()) return false;
            const auto kind = image_->types[field].kind;
            return kind == nvr::TypeKind::Unsigned || kind == nvr::TypeKind::Signed || kind == nvr::TypeKind::Bool;
        });
        std::string_view text = raw.text;
        if (!numbers || !text.starts_with('(') || !text.ends_with(')')) return raw;
        text = text.substr(1, text.size() - 2);
        std::string shown = "(";
        for (std::size_t c = 0; c < fields.size(); ++c) {
            const auto comma = text.find(", ");
            const auto part = text.substr(0, comma);
            std::uint32_t code = 0;
            const auto [end, error] = std::from_chars(part.data(), part.data() + part.size(), code);
            const bool marked = marks[c] && error == std::errc{} && end == part.data() + part.size();
            shown += (c ? ", " : "") + (marked ? character_text(code) : std::string(part));
            if (comma == std::string_view::npos) {
                if (c + 1 != fields.size()) return raw;
                break;
            }
            text = text.substr(comma + 2);
        }
        raw.text = shown + ")";
        return raw;
    }
    // An element of an array or list: a character when the collection's
    // elements are, and a nested array or list of characters in turn.
    InspectedValue element(const nvm::DebugValue& raw, const std::string& characters) const {
        if (characters.empty() || !raw.initialized || !image_ || raw.type >= image_->types.size()) return {raw};
        const auto& type = image_->types[raw.type];
        if (type.kind == nvr::TypeKind::Aggregate) return {characters == "*" ? raw : tuple_with_characters(raw, characters)};
        if (characters == "*" && type.kind == nvr::TypeKind::Unsigned && type.width == 32) return character_value(raw);
        InspectedValue result{raw};
        if (type.kind == nvr::TypeKind::Array || type.kind == nvr::TypeKind::List) result.characters = characters;
        return result;
    }
    Json variable(std::string name, const InspectedValue& value);
    Json variables(const Json& arguments);
    Json evaluate(const Json& arguments);
    InspectedValue expression(std::string_view text, const FrameRef& frame);
    FrameRef find_frame(const Json& arguments) const;
    Json set_breakpoints(const Json& arguments, bool preserve_ids = false);
    Json stack_trace(const Json& arguments);
    bool hit(Breakpoint& breakpoint, const FrameRef& frame);
    std::string interpolate(std::string_view text, const FrameRef& frame);
    void resume(Step step, std::uint64_t task);
    std::vector<std::string> array_strings(const Json& value) const {
        std::vector<std::string> result;
        for (const auto& item : value.items()) {
            if (!item.is_string()) throw std::runtime_error("expected a string array");
            result.push_back(item.string());
        }
        return result;
    }
};

bool EventSink::write(std::string_view bytes) {
    // Bound each protocol event even when an image emits a very large value.
    while (!bytes.empty()) {
        auto count = std::min<std::size_t>(bytes.size(), 16384);
        if (count < bytes.size()) {
            while (count != 0 && (static_cast<unsigned char>(bytes[count]) & 0xc0U) == 0x80U) --count;
            if (count == 0) count = std::min<std::size_t>(bytes.size(), 16384);
        }
        const auto encoded = test_output_json({}, category_, bytes.substr(0, count));
        adapter_.event("output", Json{{"category", category_}, {"output", encoded["output"]}});
        bytes.remove_prefix(count);
    }
    return true;
}

int Adapter::run() {
    for (;;) {
        std::optional<Json> message;
        try { message = read_message(input_); }
        catch (const InvalidMessage& error) {
            // A frame read whole whose body is not JSON, such as one that
            // escapes a lone surrogate: the stream is still in step, so the
            // request is answered as failed and the next one is read. The
            // answer names the request's `seq` and `command` when the body
            // reads as JSON with each escaped surrogate taken as U+FFFD, so
            // that the client can match it; otherwise `seq` 0.
            Json request{{"seq", 0}, {"command", ""}};
            std::string lenient = error.body;
            for (std::size_t at = lenient.find("\\u"); at != std::string::npos; at = lenient.find("\\u", at + 2))
                if (at + 6 <= lenient.size() && (lenient[at + 2] == 'd' || lenient[at + 2] == 'D') &&
                    std::string_view("89abcdefABCDEF").find(lenient[at + 3]) != std::string_view::npos)
                    lenient.replace(at + 2, 4, "fffd");
            try {
                const auto read = Json::parse(lenient);
                if (read.is_object() && read["seq"].is_number()) {
                    request["seq"] = read["seq"];
                    if (read["command"].is_string()) request["command"] = read["command"];
                }
            } catch (const std::exception&) {
            }
            response(request, {}, std::string("invalid request: ") + error.what());
            continue;
        }
        catch (const std::exception& error) {
            event("output", Json{{"category", "stderr"}, {"output", std::string(error.what()) + "\n"}});
            terminate();
            return 1;
        }
        if (!message) break;
        const auto& request = *message;
        if (request["type"].string() != "request") continue;
        try { handle(request); }
        catch (const std::exception& error) { response(request, {}, error.what()); }
        if (request["command"].string() == "disconnect") break;
    }
    terminate();
    return 0;
}

const nvr::SourceLocation* Adapter::location(std::uint32_t function, std::uint32_t block) const {
    const auto found = locations_.find({function, block});
    return found == locations_.end() ? nullptr : found->second;
}

// The runtime's description of a trap. A trap in a block without a source
// location (in the debugger's build, such as the release of a block's
// storage) is placed, as the stack trace places its frame, at the frame's
// last block that has one, rather than at its nearest caller's.
std::string Adapter::trap_text(const nvm::Trap& trap) const {
    auto text = nvm::describe(trap, *image_);
    if (trap.kind == nvm::TrapKind::Deadlock || trap.function == nvr::absent || location(trap.function, trap.block))
        return text;
    const auto position = execution_->debug_position();
    const auto visit = visits_.find({position.task, position.depth});
    if (position.function != trap.function || visit == visits_.end() || visit->second.function != trap.function ||
        visit->second.located == nvr::absent)
        return text;
    const auto* at = location(trap.function, visit->second.located);
    const auto suffix = nvm::location_suffix(nvm::trap_location(trap, *image_));
    if (!at || !text.ends_with(suffix)) return text;
    text.resize(text.size() - suffix.size());
    return text + " at " + at->path + ":" + std::to_string(at->line) + ":" + std::to_string(at->column);
}

std::string Adapter::location_key(const nvm::DebugPosition& position) const {
    const auto* at = location(position.function, position.block);
    return at ? at->path + ":" + std::to_string(at->line) : std::string();
}

Json Adapter::source(const nvr::SourceLocation& at) const {
    const auto found = sources_.find(at.path);
    const auto path = found == sources_.end() ? path_key(at.path, cwd_) : found->second.path;
    Json result{{"name", fs::path(path).filename().string()}, {"path", path}};
    if (found != sources_.end() && found->second.snapshot) {
        result["sourceReference"] = found->second.reference;
        result["checksums"] = Json::Array{Json{{"algorithm", "SHA256"}, {"checksum", found->second.checksum}}};
    }
    return result;
}

std::string Adapter::function_name(std::uint32_t function) const {
    if (names_ && function < names_->functions.size() && !names_->functions[function].empty())
        return names_->functions[function];
    return "function " + std::to_string(function);
}

std::string Adapter::type_name(const nvm::DebugValue& value) const {
    if (value.layout != nvr::absent && names_ && value.layout < names_->layouts.size() &&
        !names_->layouts[value.layout].empty()) return names_->layouts[value.layout];
    return image_type_name(value.type, 0);
}

// The image's type `index` as the source writes it: a list is `List<T>`
// and an array `T[]` (Collections.md), with their element types. The image
// does not name an element's class or tuple type, which stay the words
// `object` and `tuple`.
std::string Adapter::image_type_name(std::uint32_t index, unsigned depth) const {
    if (!image_ || index >= image_->types.size() || depth > 16) return "value";
    const auto& type = image_->types[index];
    switch (type.kind) {
    case nvr::TypeKind::Void: return "void";
    case nvr::TypeKind::Bool: return "bool";
    case nvr::TypeKind::Unsigned: return "uint" + std::to_string(type.width);
    case nvr::TypeKind::Signed: return "int" + std::to_string(type.width);
    case nvr::TypeKind::Float: return "float" + std::to_string(type.width);
    case nvr::TypeKind::BFloat: return "bfloat16";
    case nvr::TypeKind::Text: return "string";
    case nvr::TypeKind::Bytes: return "bytes";
    case nvr::TypeKind::Array: return image_type_name(type.reference, depth + 1) + "[]";
    case nvr::TypeKind::List: return "List<" + image_type_name(type.reference, depth + 1) + ">";
    case nvr::TypeKind::Object: return "object";
    case nvr::TypeKind::Aggregate: return "tuple";
    }
    return "value";
}

// NAME describes the adjacent policy word; it is optional provenance, so
// missing or inconsistent metadata must leave the raw value unchanged.
nvm::DebugValue Adapter::policy_value(const nvm::DebugValue& value, const nvm::DebugValue* policy,
                                      std::string_view name, std::string_view policy_name) const {
    auto result = value;
    if (!image_ || !names_ || !policy || policy_name != std::string(name) + ".policy" ||
        !value.initialized || value.bits != 0 || value.text != "nil" || value.type >= image_->types.size() ||
        image_->types[value.type].kind != nvr::TypeKind::Object || !policy->initialized ||
        policy->type >= image_->types.size() || image_->types[policy->type].kind != nvr::TypeKind::Unsigned ||
        image_->types[policy->type].width != 32 || policy->bits == 0 || policy->bits > names_->layouts.size())
        return result;
    const auto& layout = names_->layouts[static_cast<std::size_t>(policy->bits - 1)];
    if (!layout.empty()) result.text = "nil (policy " + layout + ")";
    return result;
}

template <typename TypeAt>
std::size_t Adapter::any_width(WordNames names, std::size_t size, TypeAt type_at) const {
    if (size < any_words || names.size() < any_words || !names[0].ends_with(any_marker) ||
        names[0].size() == any_marker.size()) return 0;
    const auto base = std::string_view(names[0]).substr(0, names[0].size() - any_marker.size());
    const auto named = [&](std::size_t index, std::string_view suffix) {
        return names[index].size() == base.size() + suffix.size() && names[index].starts_with(base) &&
               names[index].ends_with(suffix);
    };
    const auto typed = [&](std::size_t index, nvr::TypeKind kind, unsigned width = 0) {
        const auto type = type_at(index);
        return type < image_->types.size() && image_->types[type].kind == kind &&
               (width == 0 || image_->types[type].width == width);
    };
    if (!named(1, ".bits") || !named(2, ".text") || !named(3, ".reference") ||
        !typed(0, nvr::TypeKind::Unsigned, 32) || !typed(1, nvr::TypeKind::Unsigned, 64) ||
        !typed(2, nvr::TypeKind::Text) || !typed(3, nvr::TypeKind::Object)) return 0;
    if (size > any_words && names.size() > any_words && named(4, ".reference.policy")) {
        return typed(4, nvr::TypeKind::Unsigned, 32) ? any_words + 1 : 0;
    }
    return any_words;
}

// The words of the optional whose first word is `names[0]`, or 0: the tag
// word and every following word named under `<name>.Some.0`.
template <typename TypeAt>
std::size_t Adapter::optional_width(WordNames names, std::size_t size, TypeAt type_at) const {
    if (size < 2 || names.size() < 2 || !names[0].ends_with(optional_marker) ||
        names[0].size() == optional_marker.size()) return 0;
    const auto tag = type_at(0);
    if (tag >= image_->types.size() || image_->types[tag].kind != nvr::TypeKind::Unsigned ||
        image_->types[tag].width != 32) return 0;
    const auto head = std::string(std::string_view(names[0]).substr(0, names[0].size() - optional_marker.size())) +
                      ".Some.0";
    const auto limit = std::min(size, names.size());
    std::size_t width = 1;
    while (width < limit && names[width].starts_with(head) &&
           (names[width].size() == head.size() || names[width][head.size()] == '.')) ++width;
    return width < 2 ? 0 : width;
}

// The words of the `any` or optional that starts at `names[0]`, or 0.
template <typename TypeAt>
std::size_t Adapter::group_width(WordNames names, std::size_t size, TypeAt type_at) const {
    if (const auto width = optional_width(names, size, type_at)) return width;
    return any_width(names, size, type_at);
}

template <typename TypeAt, typename Visit>
void Adapter::bindings(WordNames names, std::size_t size, TypeAt type_at, Visit visit) const {
    for (std::size_t i = 0; i < size;) {
        const auto tail = i < names.size() ? names.subspan(i) : WordNames{};
        auto name = tail.empty() ? std::string_view{} : std::string_view(tail.front());
        if (i != 0 && !tail.empty() && name == names[i - 1] + ".policy") {
            ++i;
            continue;
        }
        const auto width = group_width(tail, size - i, [&](std::size_t offset) { return type_at(i + offset); });
        if (width) name.remove_suffix(name.ends_with(optional_marker) ? optional_marker.size() : any_marker.size());
        else if (name.ends_with(char_marker) && name.size() > char_marker.size()) name.remove_suffix(char_marker.size());
        else if (const auto marked = characters_marked(name)) name = name.substr(0, marked->first);
        visit(i, name, width);
        i += width ? width : 1;
    }
}

InspectedValue Adapter::inspect(DebugWords words, WordNames names, std::size_t width) const {
    if (width == 0) {
        // Before NVR 1.18 the marker is not one, and the word is a uint32.
        if (!words.empty() && !names.empty() && names[0].ends_with(char_marker) && words[0].initialized &&
            image_ && image_->minor_version >= nvr::char_names_minor_version && words[0].type < image_->types.size() &&
            image_->types[words[0].type].kind == nvr::TypeKind::Unsigned && image_->types[words[0].type].width == 32)
            return character_value(words[0]);
        InspectedValue result{words.size() >= 2 && names.size() >= 2 ? policy_value(words[0], &words[1], names[0], names[1])
                                                                     : words[0]};
        if (const auto marked = names.empty() ? std::nullopt : characters_marked(names[0]);
            marked && image_ && image_->minor_version >= nvr::char_names_minor_version)
            result.characters = marked->second;
        return result;
    }
    if (names.size() != 0 && names[0].ends_with(optional_marker)) return inspect_optional(words, names, width);
    if (!std::ranges::all_of(words.first(width), &nvm::DebugValue::initialized)) {
        return {{nvr::absent, 0, false, "<uninitialized>", 0}, true};
    }

    // Tags are the fixed NeuraIR tags in any.hpp. Scalar bits were zero
    // extended into the carrier, and float bits are displayed without any
    // conversion through host floating point.
    constexpr std::string_view types[]{"", "bool", "int8", "int16", "int32", "int64",
                                      "uint8", "uint16", "uint32", "uint64",
                                      "float16", "bfloat16", "float32", "float64", "string", "char"};
    const auto tag = words[0].bits;
    if (tag == any_reference_tag) {
        auto value = width > any_words ? policy_value(words[3], &words[4], names[3], names[4]) : words[3];
        value.text = "any<" + (value.bits == 0 ? std::string("nil") : type_name(value)) + "> " + value.text;
        return {std::move(value), true};
    }
    if (tag >= std::size(types)) {
        return {{nvr::absent, 0, true, "any<tag " + std::to_string(tag) + "> <invalid tag>", 0}, true};
    }
    std::string payload;
    const auto bits = words[1].bits;
    if (tag == 1) {
        payload = (bits & 1) != 0 ? "true" : "false";
    } else if (tag <= 9) {
        const auto size = 8U << ((tag - 2) % 4);
        const auto mask = size == 64 ? UINT64_MAX : (std::uint64_t{1} << size) - 1;
        const auto raw = bits & mask;
        if (tag < 6 && (raw & (std::uint64_t{1} << (size - 1)))) {
            payload = "-" + std::to_string((std::uint64_t{0} - raw) & mask);
        } else payload = std::to_string(raw);
    } else if (tag == 15) {
        payload = character_text(static_cast<std::uint32_t>(bits));
    } else if (tag < 14) {
        const std::size_t digits = tag <= 11 ? 4 : tag == 12 ? 8 : 16;
        constexpr std::string_view hex = "0123456789abcdef";
        payload = "0x";
        for (auto i = digits; i > 0; --i) payload += hex[(bits >> ((i - 1) * 4)) & 15];
    } else {
        payload = words[2].text;
    }
    return {{nvr::absent, 0, true, "any<" + std::string(types[tag]) + "> " + payload, 0}, true};
}

std::string Adapter::type_text(const InspectedValue& value) const {
    if (!value.type.empty()) return value.type;
    if (value.any) return "any";
    if (value.character) return "char";
    auto name = type_name(value.raw);
    // An array or list of characters, nested or not: the image's element
    // type is the uint32 that a char is stored as.
    if (value.characters == "*")
        if (const auto at = name.rfind("uint32"); at != std::string::npos) name.replace(at, 6, "char");
    return name;
}

// `T?` as the library's Optional enum is stored: a tag word and the words of
// the present value. It is shown as one value: `nil` when absent, else the
// present value as it would be shown without the optional.
InspectedValue Adapter::inspect_optional(DebugWords words, WordNames names, std::size_t width) const {
    if (words.size() < width || names.size() < width || width < 2 || !words[0].initialized ||
        !std::ranges::all_of(words.first(width), &nvm::DebugValue::initialized)) {
        InspectedValue result{{nvr::absent, 0, false, "<uninitialized>", 0}};
        result.type = "value";
        return result;
    }
    const auto base = std::string_view(names[0]).substr(0, names[0].size() - optional_marker.size());
    const auto prefix = std::string(base) + ".Some.0";
    const auto payload_words = words.subspan(1, width - 1);
    const auto payload_names = names.subspan(1, width - 1);
    const auto type_at = [&](std::size_t i) { return payload_words[i].type; };
    InspectedValue inner;
    // A `char` payload word is named `<name>.Some.0.$char`, and an array or
    // list of characters `<name>.Some.0.$chars...`: still one word.
    const auto marked = characters_marked(payload_names[0]);
    const bool one_word = (payload_names[0] == prefix || payload_names[0] == prefix + std::string(char_marker) ||
                           (marked && std::string_view(payload_names[0]).substr(0, marked->first) == prefix)) &&
        (payload_names.size() == 1 || (payload_names.size() == 2 && payload_names[1] == payload_names[0] + ".policy"));
    const auto nested = group_width(payload_names, payload_words.size(), type_at);
    if (one_word) {
        inner = inspect(payload_words, payload_names, 0);
        // An optional of a class or interface reference is the reference
        // itself, so an object word under `Some` is one `C?` layer of its
        // own. A function value is not: its layout is the compiler's `$signature`
        // class and its value a `$closure`, and the word's type names the
        // layout it refers to, which tells them apart even for a nil word.
        // (The root `class` is a compiler-made layout too, and is a class.)
        const auto& word = payload_words[0];
        if (word.initialized && word.type < image_->types.size() &&
            image_->types[word.type].kind == nvr::TypeKind::Object && inner.type.empty()) {
            const auto& declared = image_->types[word.type];
            const bool nil = word.bits == 0;
            std::string layout_name;
            if (!nil) layout_name = type_name(inner.raw);
            else if (declared.reference != nvr::absent && names_ && declared.reference < names_->layouts.size())
                layout_name = names_->layouts[declared.reference];
            if (layout_name.starts_with("$closure") || layout_name.starts_with("$signature")) {
                if (nil) inner.type = "func";
            } else {
                inner.type = type_text(inner) + "?";
                // Present, holding an absent `C?`: not the same as absent.
                if (nil && words[0].bits != 0) inner.raw.text = "Some(nil)";
            }
        }
    } else if (nested == payload_words.size() && nested != 0 &&
               (payload_names[0] == prefix + std::string(any_marker) ||
                payload_names[0] == prefix + std::string(optional_marker))) {
        inner = inspect(payload_words, payload_names, nested);
    } else {
        // Several words: a tuple or an enum, shown by its parts.
        std::string text = "(";
        bindings(payload_names, payload_words.size(), type_at,
                 [&](std::size_t i, std::string_view name, std::size_t part) {
            auto child = std::string(name);
            if (child.starts_with(prefix + ".")) child.erase(0, prefix.size() + 1);
            auto value = inspect(payload_words.subspan(i), payload_names.subspan(i), part);
            if (!inner.members.empty()) text += ", ";
            text += value.raw.text;
            inner.members.emplace_back(std::move(child), std::move(value));
        });
        inner.raw = {nvr::absent, 0, true, text + ")", inner.members.size()};
        const auto& first = inner.members.front().first;
        inner.type = !first.empty() && std::isdigit(static_cast<unsigned char>(first.front())) ? "tuple" : "enum";
    }
    const auto type = type_text(inner) + "?";
    if (words[0].bits == 0) {
        InspectedValue absent{{nvr::absent, 0, true, "nil", 0}};
        absent.type = type;
        return absent;
    }
    inner.type = type;
    return inner;
}

InspectedValue Adapter::record_value(DebugWords words, std::uint32_t record, bool optional,
                                     const std::vector<bool>& characters) const {
    const auto uninitialized = InspectedValue{{nvr::absent, 0, false, "<uninitialized>", 0}};
    std::size_t first = 0;
    // A `T?` of a record is typed `R?`, present or not, as the optional
    // fold types every optional (inspect_optional).
    const auto& descriptor = records_->records.at(record);
    if (optional) {
        if (words.empty() || !words[0].initialized) return uninitialized;
        if (words[0].bits == 0) {
            InspectedValue absent{{nvr::absent, 0, true, "nil", 0}};
            absent.type = descriptor.name + "?";
            return absent;
        }
        words = words.subspan(1);
        first = 1;
    }
    const auto character = [&](std::size_t at) {
        return first + at < characters.size() && characters[first + at] && words[at].initialized &&
               words[at].type < image_->types.size() && image_->types[words[at].type].kind == nvr::TypeKind::Unsigned &&
               image_->types[words[at].type].width == 32;
    };
    const auto marks = [&](std::size_t from, std::size_t count) {
        std::vector<bool> result;
        for (std::size_t at = from; at < from + count; ++at)
            result.push_back(first + at < characters.size() && characters[first + at]);
        return result;
    };
    InspectedValue result{{nvr::absent, 0, true, {}, 0}};
    result.type = descriptor.name + (optional ? "?" : "");
    result.record = true;
    std::string shown = descriptor.name + "(";
    std::size_t offset = 0;
    for (const auto& component : descriptor.components) {
        std::size_t width = component.types.size();
        InspectedValue value;
        if (component.kind == nvr::RecordComponentKind::Words) {
            if (offset + width > words.size()) return uninitialized;
            if (width == 1) {
                value = character(offset) ? character_value(words[offset]) : InspectedValue{words[offset]};
            } else {
                // A tuple or an enum component: its words in order.
                value = {{nvr::absent, 0, true, {}, 0}};
                value.type = "tuple";
                value.raw.text = "(";
                for (std::size_t w = 0; w < width; ++w) {
                    auto word = character(offset + w) ? character_value(words[offset + w])
                                                      : InspectedValue{words[offset + w]};
                    value.raw.text += (w ? ", " : "") + word.raw.text;
                    value.members.emplace_back(std::to_string(w), std::move(word));
                }
                value.raw.text += ")";
                value.raw.children = value.members.size();
            }
        } else {
            const bool nested_optional = component.kind == nvr::RecordComponentKind::OptionalRecord;
            width = nvr::record_word_types(*records_, component.record).size() + (nested_optional ? 1 : 0);
            if (offset + width > words.size()) return uninitialized;
            if (nested_optional) {
                // The tag and the record's words at their listed positions.
                std::vector<nvm::DebugValue> listed;
                std::vector<bool> listed_characters;
                const auto component_marks = marks(offset, width);
                for (const auto at : component.words) {
                    if (at >= width) return uninitialized;
                    listed.push_back(words[offset + at]);
                    listed_characters.push_back(component_marks[at]);
                }
                value = record_value(listed, component.record, true, listed_characters);
            } else {
                value = record_value(words.subspan(offset, width), component.record, false, marks(offset, width));
            }
        }
        if (!value.raw.initialized) return uninitialized;
        shown += (result.members.empty() ? "" : ", ") + component.name + ": " + value.raw.text;
        result.members.emplace_back(component.name, std::move(value));
        offset += width;
    }
    result.raw.text = shown + ")";
    result.raw.children = result.members.size();
    return result;
}

std::vector<bool> Adapter::record_characters(WordNames names, const nvr::RecordPlacement& placement) const {
    std::vector<bool> result;
    if (!image_ || image_->minor_version < nvr::char_names_minor_version) return result;
    for (const auto at : placement.words)
        result.push_back(at < names.size() && names[at].ends_with(char_marker) && names[at].size() > char_marker.size());
    return result;
}

std::optional<InspectedValue> Adapter::element_record(const nvm::DebugValue& element,
                                                      const std::string& characters) const {
    if (!records_ || !element.initialized || element.type >= image_->types.size() ||
        image_->types[element.type].kind != nvr::TypeKind::Aggregate)
        return std::nullopt;
    const auto* record = record_at(nvr::RecordPlace::Element, element.type, 0);
    if (!record) return std::nullopt;
    const auto listed = record_words(element.components, *record);
    if (!listed) return std::nullopt;
    // The collection marks its elements' char words by their positions.
    std::vector<bool> marked(element.components.size());
    for (std::string_view rest = characters; !rest.empty() && characters != "*";) {
        const auto comma = rest.find(',');
        const auto part = rest.substr(0, comma);
        std::size_t position = 0;
        const auto [end, error] = std::from_chars(part.data(), part.data() + part.size(), position);
        if (error == std::errc{} && end == part.data() + part.size() && position < marked.size()) marked[position] = true;
        rest = comma == std::string_view::npos ? std::string_view{} : rest.substr(comma + 1);
    }
    std::vector<bool> listed_characters;
    for (const auto at : record->words) listed_characters.push_back(at < marked.size() && marked[at]);
    return record_value(*listed, record->record, record->optional, listed_characters);
}

Json Adapter::variable(std::string name, const InspectedValue& inspected) {
    const auto& value = inspected.raw;
    int reference = 0;
    if (value.initialized && value.children != 0) {
        reference = reference_sequence_++;
        if (!inspected.members.empty())
            variables_.emplace(reference, Variables{Variables::Kind::Members, {}, value, {}, inspected.members});
        else variables_.emplace(reference, Variables{Variables::Kind::Children, {}, value, inspected.characters});
    }
    Json result{{"name", std::move(name)}, {"value", value.text}, {"type", type_text(inspected)},
                {"variablesReference", reference},
                {"presentationHint", Json{{"attributes", Json::Array{"readOnly"}}}}};
    if (reference != 0 && !inspected.members.empty()) {
        result["namedVariables"] = inspected.members.size();
    } else if (reference != 0) {
        if (value.layout != nvr::absent) {
            auto children = value.children;
            if (names_ && value.layout < names_->fields.size() && value.layout < image_->layouts.size()) {
                const auto& fields = names_->fields[value.layout];
                const auto& types = image_->layouts[value.layout].fields;
                children = 0;
                bindings(fields, std::min(value.children, types.size()), [&](auto i) { return types[i]; },
                         [&](auto, auto, auto) { ++children; });
            }
            result["namedVariables"] = children;
        } else result["indexedVariables"] = value.children;
    }
    return result;
}

void Adapter::launch(const Json& arguments) {
    if (launched_) throw std::runtime_error("a debug session can launch only once; start a new session to restart");
    // Debugging is direct in 0.3.0 (docs/design/Service030.md): a launch
    // that asks for the runtime service is refused before anything starts,
    // not run directly in its place.
    if (arguments.contains("runtime") &&
        !(arguments["runtime"].is_string() && arguments["runtime"].string() == "off")) {
        throw std::runtime_error("the launch setting \"runtime\" asks for the runtime service; debug sessions run "
                                 "directly in this version, so remove the setting or set it to \"off\"");
    }
    nvm::Capabilities capabilities;
    capabilities.fs = capabilities.net = capabilities.env = capabilities.clock = capabilities.entropy = true;
    // Native code can write the adapter's transport descriptors and is
    // not inspectable by this source debugger. Keep it explicitly denied.
    capabilities.native = false;
    const auto& cap = arguments["capabilities"];
    if (cap.is_object()) {
        capabilities.fs = cap["fs"].boolean(true); capabilities.net = cap["net"].boolean(true);
        capabilities.env = cap["env"].boolean(true); capabilities.clock = cap["clock"].boolean(true);
        capabilities.entropy = cap["entropy"].boolean(true);
        capabilities.raw = cap["raw"].boolean(false);
        capabilities.ebpf = cap["ebpf"].boolean(false);
        if (cap.contains("http_client")) {
            const auto& grant = cap["http_client"];
            if (grant.is_bool()) {
                capabilities.http_client = grant.boolean();
            } else if (grant.is_array()) {
                capabilities.http_client = true;
                auto& origins = capabilities.http_client_origins.emplace();
                for (const auto& origin : grant.items()) {
                    if (!origin.is_string())
                        throw std::runtime_error("capabilities.http_client must be a boolean or an array of origin strings");
                    if (!nvm::provider::valid_http_client_origin(origin.string()))
                        throw std::runtime_error("capabilities.http_client: '" + origin.string() +
                                                 "' is not an http or https origin");
                    origins.push_back(origin.string());
                }
            } else {
                throw std::runtime_error("capabilities.http_client must be a boolean or an array of origin strings");
            }
        }
    }
    cwd_ = arguments["cwd"].string(fs::current_path().string());
    cwd_ = path_key(cwd_);
    if (!fs::is_directory(cwd_)) throw std::runtime_error("debug working directory does not exist");
    fs::current_path(cwd_);
    for (const auto& [name, value] : arguments["env"].fields()) {
        if (name.empty() || name.find('=') != std::string::npos || name.find('\0') != std::string::npos)
            throw std::runtime_error("invalid environment variable name");
#ifndef _WIN32
        if (value.is_null()) ::unsetenv(name.c_str());
        else if (value.is_string() && value.string().find('\0') == std::string::npos) ::setenv(name.c_str(), value.string().c_str(), 1);
        else throw std::runtime_error("environment values must be strings or null");
#else
        // The UTF-16 environment and the C runtime's copy (W18).
        std::error_code error;
        if (value.is_null()) platform::unset_env(name, error);
        else if (value.is_string() && value.string().find('\0') == std::string::npos) platform::set_env(name, value.string(), error);
        else throw std::runtime_error("environment values must be strings or null");
        if (error) throw std::runtime_error("cannot set environment variable " + name + ": " + platform::error_message(error));
#endif
    }
    auto files = array_strings(arguments["testFiles"]);
    if (files.empty()) files = array_strings(arguments["sourceFiles"]);
    if (files.empty()) files = array_strings(arguments["files"]);
    const auto program_path = arguments["program"].string();
    if (files.empty() && !program_path.empty()) files.push_back(program_path);
    if (files.empty()) throw std::runtime_error("launch needs program or sourceFiles");
    std::vector<fs::path> inputs;
    for (const auto& file : files) inputs.emplace_back(path_key(file, cwd_));
    std::vector<fs::path> roots;
    for (const auto& root : array_strings(arguments["sourceRoots"])) roots.emplace_back(path_key(root, cwd_));
    auto library = fs::path(arguments["standardLibrary"].string());
    if (library.empty()) {
        const auto prefix = fs::path(path_key(executable_)).parent_path().parent_path();
        for (const auto& candidate : {prefix / "share/neura/stdlib", prefix / "stdlib"}) {
            if (fs::is_directory(candidate / "std")) { library = candidate; break; }
        }
    }
    SourceMap source_map;
    const SourceMapScope map_scope(source_map);
    if (inputs.front().extension() == ".nvr") {
        if (inputs.size() != 1) throw std::runtime_error("an image launch takes exactly one .nvr file");
        image_ = nvr::load(runner::read_file(inputs.front()));
    } else {
        // Lowering gathers the retired forms it typed, such as a tuple
        // literal in square brackets (E0288), from a sink at its end; with
        // none it would take them silently. The warnings are not shown.
        DiagnosticSink sink;
        const DiagnosticSinkScope sink_scope(sink);
        auto program = lower_sources(inputs, roots, library);
        if (!program.native_units.empty())
            throw std::runtime_error("source debugging of C imports needs a prebuilt .nvr image");
        {
            const auto& symbols = program.symbols;
            const auto qualified = [&](SymbolId id) {
                std::string name = symbols[id].name;
                for (auto owner = symbols[id].owner; owner < symbols.size() && symbols[owner].kind != SymbolKind::File;
                     owner = symbols[owner].owner)
                    if (!is_static_scope(symbols[owner])) name = symbols[owner].name + "." + name;
                return name;
            };
            for (SymbolId field = 0; field < symbols.size(); ++field) {
                if (symbols[field].kind != SymbolKind::Field || symbols[field].owner >= symbols.size() ||
                    !find_attribute(symbols[field], AttributeId::AccessorGet))
                    continue;
                // A class reads an inherited field through its base's getter.
                for (SymbolId type = 0; type < symbols.size(); ++type) {
                    unsigned depth = 0;
                    for (auto scope = type; scope < symbols.size() && depth++ < 64; scope = symbols[scope].base)
                        if (scope == symbols[field].owner) {
                            getters_.insert(qualified(type) + "." + symbols[field].name);
                            break;
                        }
                }
            }
        }
        for (const auto& file : source_map.files()) {
            const auto label = backend::source_label(program, file->name());
            sources_.emplace(label, Source{file->name(), file, source_sequence_++, source_checksum(*file)});
        }
        const auto test_filter = arguments["testFilter"].string(arguments["testId"].string());
        if (test_filter.empty()) {
            image_ = backend::build(std::move(program), backend::BuildOptions{false, true, false, true}).image;
        } else {
            const auto id_root = fs::path(arguments["workspaceRoot"].string(arguments["workspaceFolder"].string(cwd_.string())));
            const auto tests = discover_tests(program, inputs, id_root);
            const auto test = std::find_if(tests.begin(), tests.end(), [&](const auto& item) { return item.id == test_filter; });
            if (test == tests.end()) throw std::runtime_error("selected test no longer exists: " + test_filter);
            const auto symbol = test->symbol;
            require_valid_lowered_ir(program, "before debug specialization");
            specialize(program);
            check_using_results(program);
            check_storage(program, StorageStage::Specialized);
            materialize_reference_storage(program);
            check_inline_limit(program);
            require_valid_ir(program, "before debug conversion");
            backend::ConversionOptions conversion;
            conversion.entries = {symbol};
            conversion.lift_hints = false;
            conversion.debug_statements = true;
            image_ = backend::convert(program, conversion).image;
        }
        // Load through the regular verifier before running generated code.
        image_ = nvr::load(nvr::encode(*image_));
    }
    if (!image_->source_map || image_->source_map->empty())
        throw std::runtime_error("the image has no source map; rebuild without --no-source-map");
    names_ = nvr::decode_names(*image_);
    if (const auto table = nvr::decode_nullability(*image_); table.present && table.problem.empty())
        for (const auto& record : table.records)
            if (record.may_be_nil)
                optional_declarations_.insert({static_cast<std::uint8_t>(record.kind), record.index, record.sub});
    if (const auto reads = nvr::decode_getter_reads(*image_)) getter_reads_.insert(reads->begin(), reads->end());
    if (image_->minor_version >= nvr::record_descriptors_minor_version) {
        records_ = nvr::decode_record_descriptors(*image_);
        if (records_)
            for (const auto& placement : records_->placements)
                if (!placement.words.empty())
                    record_places_.emplace(std::tuple{placement.place, placement.owner,
                                                      std::size_t{placement.words.front()}},
                                           placement);
    }
    for (const auto& at : *image_->source_map) {
        locations_.emplace(std::pair{at.function, at.block}, &at);
        if (!sources_.contains(at.path)) {
            const auto resolved = path_key(at.path, arguments["sourceRoot"].string(cwd_.string()));
            sources_.emplace(at.path, Source{resolved, {}, 0, {}});
        }
    }
    program_input_ = std::make_unique<ProgramInput>();
    launch_arguments_ = arguments;
    capabilities_ = std::move(capabilities);
    stop_on_entry_ = arguments["stopOnEntry"].boolean(false);
    launched_ = true;
    // Breakpoints often arrive before launch. Revalidate them against the
    // compiled source map now that executable locations are known.
    for (auto& [path, points] : breakpoints_) {
        Json list = Json::Array{};
        for (const auto& point : points) list.push_back(Json{{"id", point.id}, {"line", point.line}, {"condition", point.condition},
            {"hitCondition", point.hit_condition}, {"logMessage", point.log_message}});
        const auto updated = set_breakpoints(Json{{"source", Json{{"path", path}}}, {"breakpoints", list}}, true);
        for (const auto& point : updated["breakpoints"].items()) event("breakpoint", Json{{"reason", "changed"}, {"breakpoint", point}});
    }
}

Json Adapter::set_breakpoints(const Json& arguments, bool preserve_ids) {
    const auto path = path_key(arguments["source"]["path"].string(), cwd_.empty() ? fs::current_path() : cwd_);
    std::vector<Breakpoint> points;
    Json result = Json::Array{};
    for (const auto& item : arguments["breakpoints"].items()) {
        Breakpoint point;
        point.id = preserve_ids ? static_cast<int>(item["id"].integer()) : breakpoint_sequence_++;
        point.path = path;
        point.line = static_cast<int>(item["line"].integer());
        point.condition = item["condition"].string();
        point.hit_condition = item["hitCondition"].string();
        point.log_message = item["logMessage"].string();
        if (point.line < 1) point.message = "breakpoint line must be positive";
        else if (!image_) point.message = "pending program launch";
        else {
            int best = std::numeric_limits<int>::max();
            const nvr::SourceLocation* chosen = nullptr;
            for (const auto& at : *image_->source_map) {
                const auto found = sources_.find(at.path);
                if (found == sources_.end() || found->second.path != path || at.line < static_cast<unsigned>(point.line)) continue;
                if (at.line < static_cast<unsigned>(best)) { best = static_cast<int>(at.line); chosen = &at; }
            }
            if (chosen) {
                point.verified = true;
                if (best != point.line) point.message = "moved to the next executable source location";
                point.line = best;
                point.column = static_cast<int>(chosen->column);
                if (const auto found = sources_.find(chosen->path); found != sources_.end() && found->second.snapshot) {
                    const auto line = found->second.snapshot->line_text(static_cast<std::size_t>(point.line - 1));
                    point.column = static_cast<int>(utf16_column(line, chosen->column));
                    std::error_code error;
                    if (fs::is_regular_file(path, error) && changed_since_compilation(path, *found->second.snapshot)) {
                        point.verified = false;
                        point.message = "source changed since compilation; restart debugging to rebuild";
                    }
                }
            } else point.message = "no executable location at or after this line in the compiled program";
        }
        Json encoded{{"id", point.id}, {"verified", point.verified}, {"line", point.line}, {"column", point.column}};
        if (!point.message.empty()) encoded["message"] = point.message;
        result.push_back(std::move(encoded));
        points.push_back(std::move(point));
    }
    breakpoints_[path] = std::move(points);
    return Json{{"breakpoints", result}};
}

void Adapter::terminate() {
    terminate_.store(true);
    if (program_input_) program_input_->close_input();
    condition_.notify_all();
    if (worker_.joinable()) worker_.join();
}

void Adapter::resume(Step step, std::uint64_t task) {
    if (!launched_) throw std::runtime_error("no program has been launched");
    if (!stopped_) throw std::runtime_error("the program is not stopped");
    step_ = step;
    step_origin_ = current_position_;
    if (step != Step::Continue && task != current_position_.task) {
        const auto thread = std::find_if(snapshot_.threads.begin(), snapshot_.threads.end(),
                                         [&](const auto& value) { return value.id == task; });
        if (thread == snapshot_.threads.end() || thread->frames.empty())
            throw std::runtime_error("the selected task has no active frame");
        const auto& frame = thread->frames.front();
        step_origin_ = nvm::DebugPosition{task, frame.function, frame.block, thread->frames.size()};
    }
    step_location_ = location_key(step_origin_);
    stopped_ = false;
    frames_.clear(); variables_.clear();
    condition_.notify_all();
}

void Adapter::stopped(std::string reason, const nvm::DebugPosition& position,
                      std::string description, std::vector<int> breakpoint_ids) {
    std::unique_lock lock(mutex_);
    if (terminate_.load()) return;
    current_position_ = position;
    snapshot_ = execution_->debug_snapshot();
    stopped_ = true;
    frames_.clear(); variables_.clear();
    Json body{{"reason", std::move(reason)}, {"threadId", position.task + 1}, {"allThreadsStopped", true}};
    if (!description.empty()) body["description"] = std::move(description);
    if (!breakpoint_ids.empty()) {
        Json ids = Json::Array{};
        for (int id : breakpoint_ids) ids.push_back(id);
        body["hitBreakpointIds"] = std::move(ids);
    }
    event("stopped", std::move(body));
    condition_.wait(lock, [&] { return !stopped_ || terminate_.load(); });
}

bool Adapter::hit(Breakpoint& point, const FrameRef& frame) {
    ++point.hits;
    if (!point.hit_condition.empty()) {
        std::string_view text(point.hit_condition);
        std::string_view op = "==";
        for (auto candidate : {std::string_view(">="), std::string_view("<="), std::string_view("=="), std::string_view(">"), std::string_view("<"), std::string_view("%")}) {
            if (text.starts_with(candidate)) { op = candidate; text.remove_prefix(candidate.size()); break; }
        }
        while (!text.empty() && text.front() == ' ') text.remove_prefix(1);
        std::uint64_t count = 0;
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), count);
        if (error != std::errc{} || end != text.data() + text.size() || count == 0)
            throw std::runtime_error("hit condition must be a positive count, >= N, > N, <= N, < N, or % N");
        const bool matches = op == ">=" ? point.hits >= count : op == ">" ? point.hits > count :
                             op == "<=" ? point.hits <= count : op == "<" ? point.hits < count :
                             op == "%" ? point.hits % count == 0 : point.hits == count;
        if (!matches) return false;
    }
    if (!point.condition.empty()) {
        const auto value = expression(point.condition, frame);
        if (value.raw.text != "true" && value.raw.text != "false") throw std::runtime_error("breakpoint condition must be Boolean");
        if (value.raw.text == "false") return false;
    }
    return true;
}

std::string Adapter::interpolate(std::string_view text, const FrameRef& frame) {
    std::string result;
    while (!text.empty()) {
        const auto open = text.find('{');
        if (open == std::string_view::npos) { result += text; break; }
        result += text.substr(0, open);
        text.remove_prefix(open + 1);
        const auto close = text.find('}');
        if (close == std::string_view::npos) { result += '{'; result += text; break; }
        try { result += expression(text.substr(0, close), frame).raw.text; }
        catch (const std::exception& error) { result += "<" + std::string(error.what()) + ">"; }
        text.remove_prefix(close + 1);
    }
    return result;
}

bool Adapter::should_stop(const nvm::DebugPosition& position, bool visit) {
    std::unique_lock lock(mutex_);
    if (terminate_.load()) return false;
    if (pause_.exchange(false)) { lock.unlock(); stopped("pause", position); return true; }
    const auto key = location_key(position);
    if (key.empty()) return false;
    // A return to a line the frame is already on is no new visit, so no
    // breakpoint hits there; a step that leaves the frame it started in ends
    // there, in its caller.
    if (!visit) {
        if (step_ == Step::Continue || position.task != step_origin_.task || position.depth >= step_origin_.depth)
            return false;
        lock.unlock(); stopped("step", position); return true;
    }
    if (stop_on_entry_) {
        stop_on_entry_ = false;
        lock.unlock(); stopped("entry", position); return true;
    }
    const auto* at = location(position.function, position.block);
    std::vector<int> hit_ids;
    std::string error;
    const auto found = sources_.find(at->path);
    if (found != sources_.end()) {
        const auto breakpoints = breakpoints_.find(found->second.path);
        if (breakpoints != breakpoints_.end()) {
            snapshot_ = execution_->debug_snapshot();
            FrameRef frame{};
            for (std::size_t i = 0; i < snapshot_.threads.size(); ++i)
                if (snapshot_.threads[i].id == position.task) { frame.thread = i; break; }
            for (auto& point : breakpoints->second) {
                if (!point.verified || point.line != static_cast<int>(at->line)) continue;
                try {
                    if (!hit(point, frame)) continue;
                    if (!point.log_message.empty()) {
                        event("output", Json{{"category", "console"}, {"output", interpolate(point.log_message, frame) + "\n"},
                                              {"source", source(*at)}, {"line", at->line}});
                    } else hit_ids.push_back(point.id);
                } catch (const std::exception& failure) {
                    hit_ids.push_back(point.id);
                    error = std::string("breakpoint evaluation failed: ") + failure.what();
                }
            }
        }
    }
    if (!hit_ids.empty()) { lock.unlock(); stopped("breakpoint", position, error, hit_ids); return true; }
    const bool changed = key != step_location_ || position.function != step_origin_.function || position.task != step_origin_.task;
    const bool step = step_ == Step::Into ? position.task == step_origin_.task && changed :
                      step_ == Step::Over ? position.task == step_origin_.task && position.depth <= step_origin_.depth && changed :
                      step_ == Step::Out ? position.task == step_origin_.task && position.depth < step_origin_.depth : false;
    if (step) { lock.unlock(); stopped("step", position); return true; }
    return false;
}

void Adapter::execute() {
    try {
        EventSink output(*this, "stdout"), error(*this, "stderr");
        nvm::DescriptorSource input(program_input_->descriptor());
        const auto& capabilities = capabilities_;
        nvm::ConsoleWriteLine console(output);
        nvm::StandardServices services(output, error, input, capabilities);
        // A server image binds here too; without a server host its
        // application services answer error 14.
        nvm::ApplicationServices application(nullptr, false, false);
        nvm::SecretServices secrets(capabilities.entropy);
        nvm::HostRegistry registry;
        registry.add(console); services.register_all(registry); application.register_all(registry);
        secrets.register_all(registry);
        const auto bindings = nvm::bind(*image_, registry);
        auto modes = nvm::host_modes_for(*image_, bindings);
        nvm::RunLimits limits;
        limits.tier = 0;
        limits.jit = jit::Mode::Off;
        // A trap shows the frames and the region entries they hold.
        limits.keep_regions_at_end = true;
        limits.host_modes = &modes;
        // The tasks that finished since the last step, whose visits below
        // are dropped, so a session with many tasks keeps only live ones.
        struct FinishedTasks final : nvm::TaskObserver {
            std::vector<std::uint64_t> tasks;
            void event(const nvm::TaskEvent& event) override {
                if (event.kind == nvm::TaskEvent::Kind::Finish) tasks.push_back(event.task);
            }
        } finished;
        limits.observer = &finished;
        if (launch_arguments_["maxSteps"].is_number()) {
            const auto value = launch_arguments_["maxSteps"].integer();
            if (value <= 0) throw std::runtime_error("maxSteps must be positive");
            limits.max_steps = static_cast<std::uint64_t>(value);
        }
        // The region cells of NVR 1.7 images; a run limit like maxSteps.
        if (launch_arguments_["maxStackCells"].is_number()) {
            const auto value = launch_arguments_["maxStackCells"].integer();
            if (value <= 0) throw std::runtime_error("maxStackCells must be positive");
            limits.max_stack_cells = static_cast<std::uint64_t>(value);
        }
        auto execution = std::make_unique<nvm::Execution>(*image_, array_strings(launch_arguments_["args"]), limits);
        { const std::lock_guard lock(mutex_); execution_ = std::move(execution); }
        nvm::SteadyTaskClock clock;
        nvm::PendingRequests pending(clock);
        std::vector<std::int64_t> scratch, outputs;
        std::optional<nvm::Event> final;
        // The line each active frame, by task and depth, is visiting, and the
        // blocks of that line it has run in this visit.
        // A block that ends in a select, or in the end of a scope, carries
        // the position of the statement's header, which the frame visited
        // when the statement began: a select first evaluates its arms'
        // operands on their own lines, then waits, binds the committed
        // arm's result and runs its body; a scope runs its body, then
        // waits for its tasks.
        const auto ends_statement = [&](const nvm::DebugPosition& position) {
            if (position.function >= image_->functions.size()) return false;
            const auto& blocks = image_->functions[position.function].blocks;
            if (position.block >= blocks.size()) return false;
            return std::ranges::any_of(blocks[position.block].exits, [](const nvr::Exit& exit) {
                return exit.kind == nvr::ExitKind::Scheduler &&
                       (exit.scheduler == nvr::SchedulerOp::Select || exit.scheduler == nvr::SchedulerOp::ScopeExit);
            });
        };
        auto& visits = visits_;
        visits.clear();
        const auto deliver = [&](std::vector<nvm::PendingRequests::Done> done) {
            for (const auto& answer : done) execution_->deliver(answer.sequence, answer.completion);
        };
        while (!terminate_.load()) {
            nvm::Execution::GraphStep graph_step;
            auto event_value = execution_->begin_step(graph_step);
            for (const auto task : finished.tasks)
                visits.erase(visits.lower_bound({task, 0}), visits.lower_bound({task + 1, 0}));
            finished.tasks.clear();
            if (!event_value) {
                const auto position = execution_->debug_position();
                const auto key = location_key(position);
                // One stop per dynamic source-line visit of a frame. A visit
                // starts when the frame reaches the line from another line,
                // or loops back to a block of the line it already ran. The
                // lowered blocks of one statement, the calls it makes and the
                // returns to it are the same visit. A block with no source
                // location (a generated value member) is no visit and leaves
                // the frames' visits as they are. The wait of a select or a
                // scope, on the header's line, continues the statement the
                // frame began there: it and the blocks after it on the lines
                // the frame visited since then (a select's arms) are no new
                // visit, until the frame reaches another line.
                bool visit = false, returned = false;
                if (!key.empty()) {
                    const auto frame = std::pair{position.task, position.depth};
                    for (auto deeper = visits.upper_bound(frame);
                         deeper != visits.end() && deeper->first.first == position.task;) {
                        deeper = visits.erase(deeper);
                        returned = true;
                    }
                    auto& current = visits[frame];
                    if (current.function != position.function) {
                        current = FrameVisit{};
                        current.function = position.function;
                    }
                    const bool changed = current.location != key;
                    const auto began = current.began.find(key);
                    const auto ran = current.ran.find(position.block);
                    // The statement runs again (a loop around it) when the
                    // frame reruns a block it ran since the statement
                    // began, other than the wait it may resume at.
                    const bool again = !current.continuing.empty() && position.block != current.waiting &&
                                       ran != current.ran.end() && ran->second >= current.since;
                    if (!again && began != current.began.end() && ends_statement(position)) {
                        // The lines whose last visit began since then, in
                        // time proportional to their number.
                        current.since = began->second;
                        current.waiting = position.block;
                        current.continuing.clear();
                        for (auto line = current.lines.find(began->second); line != current.lines.end(); ++line)
                            current.continuing.insert(line->second);
                    } else if (again || !current.continuing.contains(key)) {
                        current.continuing.clear();
                        current.waiting = nvr::absent;
                        visit = again || changed || current.blocks.contains(position.block);
                    }
                    if (visit || changed) {
                        current.location = key;
                        current.blocks.clear();
                    }
                    if (visit) {
                        auto& order = current.began[key];
                        if (order != 0) current.lines.erase(order);
                        order = ++current.visits;
                        current.lines.emplace(order, key);
                    }
                    current.blocks.insert(position.block);
                    current.ran[position.block] = current.visits;
                    current.located = position.block;
                }
                if (visit || pause_.load()) should_stop(position);
                else if (returned) should_stop(position, false);
                if (terminate_.load()) break;
                const auto& graph = image_->graphs[graph_step.graph];
                outputs.resize(graph.outputs.size());
                const auto overflow = nvm::evaluate_outputs(graph, graph_step.inputs, scratch, outputs);
                if (overflow) event_value = execution_->fail_step(*overflow);
                else event_value = execution_->finish_step(outputs);
            }
            if (!event_value) continue;
            const auto& at = *event_value;
            if (at.kind == nvm::Event::Kind::Completed || at.kind == nvm::Event::Kind::Trapped) { final = at; break; }
            if (at.kind == nvm::Event::Kind::HostRequest) {
                auto request = at.request;
                auto* service = bindings.services.at(request.import);
                if (at.overlapping) {
                    request.now = clock.now();
                    pending.add(request.sequence, service->begin(request), service->cancellable());
                } else if (service->overlapping()) {
                    // Serial images still issue exactly one request at a
                    // time. Use the provider's asynchronous form solely to
                    // keep adapter pause/disconnect responsive while waiting.
                    request.now = clock.now();
                    nvm::PendingRequests synchronous(clock, pending.backend());
                    synchronous.add(request.sequence, service->begin(request), service->cancellable());
                    while (!terminate_.load()) {
                        const auto answers = synchronous.poll();
                        if (!answers.empty()) { execution_->complete(answers.front().completion); break; }
                        if (pause_.exchange(false)) stopped("pause", execution_->debug_position(), "program is waiting for host input or a timer");
                        std::this_thread::sleep_for(std::chrono::milliseconds(2));
                    }
                } else {
                    const auto answer = service->invoke(request);
                    pending.apply_service_selection(request, service->signature(), answer);
                    execution_->complete(answer);
                }
            } else if (at.kind == nvm::Event::Kind::Cancel) pending.cancel(at.sequence);
            else {
                // What this poll delivers, or a timer it fires, already wakes a
                // task: waiting for another event then would wait forever when
                // the answer arrived before the Waiting event (a started
                // request that completed while the program was stopped).
                auto ready = pending.poll();
                bool woke = !ready.empty();
                deliver(std::move(ready));
                if (at.timer && execution_->advance_clock(clock.now()) != 0) woke = true;
                if (at.kind == nvm::Event::Kind::Waiting && !woke) {
                    // Poll in short intervals so disconnect and pause remain
                    // responsive while a socket, host request, or timer waits.
                    while (!terminate_.load()) {
                        const auto done = pending.poll();
                        if (!done.empty()) { deliver(done); break; }
                        if (at.timer && execution_->advance_clock(clock.now()) != 0) break;
                        if (pause_.exchange(false)) stopped("pause", execution_->debug_position(), "program is waiting for host I/O or a timer");
                        std::this_thread::sleep_for(std::chrono::milliseconds(2));
                    }
                }
            }
        }
        if (final && final->kind == nvm::Event::Kind::Trapped && !terminate_.load()) {
            { const std::lock_guard lock(mutex_); trap_ = final->trap; }
            const auto position = execution_->debug_position();
            if (trap_stops_) stopped("exception", position, trap_text(final->trap));
            event("output", Json{{"category", "stderr"}, {"output", trap_text(final->trap) + "\n"}});
        }
        services.end_run();
        const int status = final ? final->kind == nvm::Event::Kind::Completed ? final->status : nvm::exit_status(final->trap) : 0;
        { const std::lock_guard lock(mutex_); stopped_ = false; }
        event("exited", Json{{"exitCode", status}});
        event("terminated");
    } catch (const std::exception& error) {
        { const std::lock_guard lock(mutex_); stopped_ = false; }
        event("output", Json{{"category", "stderr"}, {"output", std::string(error.what()) + "\n"}});
        event("exited", Json{{"exitCode", 1}});
        event("terminated");
    }
}

Json Adapter::stack_trace(const Json& arguments) {
    const auto id = static_cast<std::uint64_t>(arguments["threadId"].integer(1) - 1);
    const auto thread = std::find_if(snapshot_.threads.begin(), snapshot_.threads.end(), [&](const auto& t) { return t.id == id; });
    if (thread == snapshot_.threads.end()) throw std::runtime_error("unknown task");
    const auto thread_index = static_cast<std::size_t>(thread - snapshot_.threads.begin());
    const auto start = static_cast<std::size_t>(std::max<std::int64_t>(0, arguments["startFrame"].integer()));
    const auto requested = arguments["levels"].integer(100);
    const auto count = requested <= 0 ? thread->frames.size() : static_cast<std::size_t>(requested);
    Json result = Json::Array{};
    for (auto i = start; i < thread->frames.size() && i - start < count; ++i) {
        const auto& frame = thread->frames[i];
        const int reference = reference_sequence_++;
        frames_.emplace(reference, FrameRef{thread_index, i});
        // A frame stopped in a block without a source location is shown at
        // the last block of the frame that has one. A frame that never had
        // one (a generated value member) has no source, and line and column
        // 0, which the protocol says a client ignores when the source is
        // missing.
        Json value{{"id", reference}, {"name", function_name(frame.function)}, {"line", 0}, {"column", 0}};
        const auto* at = location(frame.function, frame.block);
        if (!at) {
            const auto visit = visits_.find({thread->id, thread->frames.size() - i});
            if (visit != visits_.end() && visit->second.function == frame.function &&
                visit->second.located != nvr::absent)
                at = location(frame.function, visit->second.located);
        }
        if (at) {
            value["source"] = source(*at); value["line"] = at->line;
            std::size_t column = at->column;
            if (const auto found = sources_.find(at->path); found != sources_.end() && found->second.snapshot)
                column = utf16_column(found->second.snapshot->line_text(at->line - 1), at->column);
            value["column"] = column;
        } else value["presentationHint"] = "subtle";
        result.push_back(std::move(value));
    }
    return Json{{"stackFrames", result}, {"totalFrames", thread->frames.size()}};
}

Adapter::FrameRef Adapter::find_frame(const Json& arguments) const {
    if (arguments["frameId"].is_number()) {
        const auto found = frames_.find(static_cast<int>(arguments["frameId"].integer()));
        if (found == frames_.end()) throw std::runtime_error("frame is no longer valid");
        return found->second;
    }
    for (std::size_t i = 0; i < snapshot_.threads.size(); ++i)
        if (snapshot_.threads[i].id == current_position_.task && !snapshot_.threads[i].frames.empty()) return {i, 0};
    throw std::runtime_error("no active frame");
}

Json Adapter::variables(const Json& arguments) {
    const auto found = variables_.find(static_cast<int>(arguments["variablesReference"].integer()));
    if (found == variables_.end()) throw std::runtime_error("variables are no longer valid");
    const auto reference = found->second;
    const auto start = static_cast<std::size_t>(std::max<std::int64_t>(0, arguments["start"].integer()));
    auto count = static_cast<std::size_t>(std::max<std::int64_t>(0, arguments["count"].integer(100)));
    if (count == 0) count = 1000;
    count = std::min<std::size_t>(count, 1000);
    Json result = Json::Array{};
    // The place whose words are listed, for its record descriptors.
    std::optional<std::pair<nvr::RecordPlace, std::uint32_t>> place;
    // `kind` and `owner` name the declarations the words belong to in the
    // image's OPTN records, where a one-word `C?` is told from a `C`.
    const auto append = [&](DebugWords raw, WordNames names, std::size_t first, std::size_t index_offset = 0,
                            std::optional<std::pair<nvr::NullableKind, std::uint32_t>> owner = std::nullopt) {
        std::size_t position = 0;
        std::size_t covered = 0;
        bindings(names, raw.size(), [&](auto i) { return raw[i].type; },
                 [&](std::size_t i, std::string_view name, std::size_t width) {
            if (i < covered) return;
            // A record's words are one variable, named by its binding.
            if (const auto* record = place && records_ ? record_at(place->first, place->second, i) : nullptr) {
                const auto listed = record_words(raw, *record);
                if (listed && !name.empty()) {
                    covered = std::max(covered, record_span(*record).second);
                    if (reference.kind != Variables::Kind::Children && name.starts_with('$')) return;
                    const auto logical = position++;
                    if (logical < first || logical - first >= count) return;
                    auto displayed = std::string(name.substr(0, name.find('.')));
                    if (displayed.starts_with("$local") && displayed.find(':') != std::string::npos)
                        displayed = displayed.substr(displayed.find(':') + 1);
                    result.push_back(variable(std::move(displayed),
                                              record_value(*listed, record->record, record->optional,
                                                           record_characters(names, *record))));
                    return;
                }
            }
            if (reference.kind == Variables::Kind::Locals && name.empty()) return;
            if (reference.kind != Variables::Kind::Children && name.starts_with('$')) return;
            const auto logical = position++;
            if (logical < first || logical - first >= count) return;
            auto displayed = std::string(name);
            // A generator's state names a moved local `$local<M>:<name>`
            // (docs/design/Lifetime030.md): show the source name.
            if (displayed.starts_with("$local") && displayed.find(':') != std::string::npos)
                displayed = displayed.substr(displayed.find(':') + 1);
            if (name.empty()) {
                displayed = reference.kind == Variables::Kind::Globals ? "global " + std::to_string(i)
                            : "[" + std::to_string(index_offset + i) + "]";
            }
            if (names.empty())
                if (auto element = element_record(raw[i], reference.characters)) {
                    result.push_back(variable(std::move(displayed), *element));
                    return;
                }
            const auto tail = i < names.size() ? names.subspan(i) : WordNames{};
            auto value = inspect(raw.subspan(i), tail, width);
            if (reference.kind == Variables::Kind::Children && name.empty())
                value = element(raw[i], reference.characters);
            if (owner && width == 0 && value.raw.initialized && value.raw.type < image_->types.size() &&
                image_->types[value.raw.type].kind == nvr::TypeKind::Object &&
                (owner->first == nvr::NullableKind::Global
                     ? declared_optional(owner->first, static_cast<std::uint32_t>(i), 0)
                     : declared_optional(owner->first, owner->second, static_cast<std::uint32_t>(i))))
                value.type = type_name(value.raw) + "?";
            result.push_back(variable(std::move(displayed), std::move(value)));
        });
    };
    if (reference.kind == Variables::Kind::Locals) {
        const auto& frame = snapshot_.threads.at(reference.frame.thread).frames.at(reference.frame.frame);
        place = std::pair{nvr::RecordPlace::Slot, frame.function};
        if (names_ && frame.function < names_->slots.size())
            append(frame.slots, names_->slots[frame.function], start, 0,
                   std::pair{nvr::NullableKind::Parameter, frame.function});
    } else if (reference.kind == Variables::Kind::Globals) {
        append(snapshot_.globals, names_ ? WordNames(names_->globals) : WordNames{}, start, 0,
               std::pair{nvr::NullableKind::Global, std::uint32_t{0}});
    } else if (reference.kind == Variables::Kind::Members) {
        for (std::size_t i = start; i < reference.members.size() && i - start < count; ++i)
            result.push_back(variable(reference.members[i].first, reference.members[i].second));
    } else {
        // Fetch raw neighbors before paginating logical object fields.
        const bool named = reference.value.layout != nvr::absent && names_ && reference.value.layout < names_->fields.size();
        std::vector<nvm::DebugValue> raw;
        if (named) {
            // The runtime caps each request at 1000 raw fields. Fetch all
            // chunks so source-level pages can cross a companion word.
            for (std::size_t offset = 0; offset < reference.value.children; offset += 1000) {
                auto chunk = execution_->debug_children(reference.value.type, reference.value.bits, offset, 1000);
                if (chunk.empty()) break;
                raw.insert(raw.end(), chunk.begin(), chunk.end());
            }
            place = std::pair{nvr::RecordPlace::Field, reference.value.layout};
            append(raw, names_->fields[reference.value.layout], start, 0,
                   std::pair{nvr::NullableKind::Field, reference.value.layout});
        } else {
            raw = execution_->debug_children(reference.value.type, reference.value.bits, start, count);
            append(raw, {}, 0, start);
        }
    }
    return Json{{"variables", result}};
}

InspectedValue Adapter::expression(std::string_view text, const FrameRef& selected) {
    if (text.size() > 4096) throw std::runtime_error("debug expression is too long");
    // A deliberately read-only subset: names, direct object fields, indexed
    // values, Boolean logic and scalar comparisons. No calls, assignments,
    // casts or getter evaluation can cross into program execution.
    struct Parser {
        Adapter& adapter;
        std::string_view input;
        FrameRef frame;
        std::size_t position = 0;
        unsigned depth = 0;
        // Skipped logical operands are still parsed for valid syntax, but
        // never resolve names or inspect program storage.
        bool evaluating = true;
        void space() { while (position < input.size() && (input[position] == ' ' || input[position] == '\t')) ++position; }
        bool take(std::string_view token) {
            space();
            if (input.substr(position, token.size()) != token) return false;
            position += token.size(); return true;
        }
        static bool word_char(char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
        }
        // The word `w` as a whole word, not the start of a longer name.
        bool keyword(std::string_view w) {
            space();
            if (input.substr(position, w.size()) != w ||
                (position + w.size() < input.size() && word_char(input[position + w.size()]))) return false;
            position += w.size(); return true;
        }
        // Whether the next text is `op` and not the start of `longer`.
        bool at_operator(std::string_view op, std::string_view longer = {}) {
            space();
            return input.substr(position, op.size()) == op &&
                   (longer.empty() || input.substr(position, longer.size()) != longer);
        }
        bool is_text(const InspectedValue& value) const {
            const auto& raw = value.raw;
            if (raw.type < adapter.image_->types.size()) return adapter.image_->types[raw.type].kind == nvr::TypeKind::Text;
            return raw.type == nvr::absent && raw.text.starts_with('"');
        }
        // A text as the runtime shows it (Execution::State::debug_value):
        // quoted and escaped, its first 512 bytes, then `…`.
        static std::string quoted(std::string_view bytes) {
            std::string text = "\"";
            auto limit = std::min<std::size_t>(bytes.size(), 512);
            while (limit != 0 && limit < bytes.size() && (static_cast<unsigned char>(bytes[limit]) & 0xc0U) == 0x80U)
                --limit;
            for (std::size_t i = 0; i < limit; ++i) {
                const auto c = static_cast<unsigned char>(bytes[i]);
                if (c == '\n') text += "\\n";
                else if (c == '\r') text += "\\r";
                else if (c == '\t') text += "\\t";
                else if (c == '"' || c == '\\') { text += '\\'; text += static_cast<char>(c); }
                else if (c >= 32) text += static_cast<char>(c);
                else {
                    constexpr char digits[] = "0123456789abcdef";
                    text += "\\u00";
                    text += digits[c >> 4];
                    text += digits[c & 15];
                }
            }
            if (limit < bytes.size()) text += "…";
            return text + '"';
        }
        // The bytes of a text that `quoted` shows whole; nothing for one it
        // shows shortened, as its flag says, or with the mark of a storage
        // region.
        static std::optional<std::string> unquoted(const nvm::DebugValue& value) {
            std::string_view text = value.text;
            if (value.shortened || text.size() < 2 || text.front() != '"' || text.back() != '"') return std::nullopt;
            text = text.substr(1, text.size() - 2);
            std::string bytes;
            for (std::size_t i = 0; i < text.size(); ++i) {
                if (text[i] != '\\') { bytes += text[i]; continue; }
                if (++i == text.size()) return std::nullopt;
                switch (text[i]) {
                case 'n': bytes += '\n'; break;
                case 'r': bytes += '\r'; break;
                case 't': bytes += '\t'; break;
                case '"': case '\\': bytes += text[i]; break;
                case 'u': {
                    unsigned value = 0;
                    if (i + 4 >= text.size() ||
                        std::from_chars(text.data() + i + 1, text.data() + i + 5, value, 16).ptr != text.data() + i + 5)
                        return std::nullopt;
                    bytes += static_cast<char>(value);
                    i += 4;
                    break;
                }
                default: return std::nullopt;
                }
            }
            return bytes;
        }
        InspectedValue text(std::string bytes) const {
            InspectedValue value{{type(nvr::TypeKind::Text), 0, true, quoted(bytes), 0}};
            value.raw.shortened = bytes.size() > 512;
            return value;
        }
        std::string name() {
            space();
            const auto start = position;
            if (position == input.size() || !((input[position] >= 'a' && input[position] <= 'z') ||
                (input[position] >= 'A' && input[position] <= 'Z') || input[position] == '_'))
                throw std::runtime_error("expected a variable name");
            while (position < input.size() && ((input[position] >= 'a' && input[position] <= 'z') ||
                   (input[position] >= 'A' && input[position] <= 'Z') ||
                   (input[position] >= '0' && input[position] <= '9') || input[position] == '_')) ++position;
            return std::string(input.substr(start, position - start));
        }
        std::uint32_t type(nvr::TypeKind kind, unsigned width = 0) const {
            for (std::uint32_t i = 0; i < adapter.image_->types.size(); ++i)
                if (adapter.image_->types[i].kind == kind && (width == 0 || adapter.image_->types[i].width == width)) return i;
            return nvr::absent;
        }
        // An index, which must be an integer below `count`.
        std::uint64_t integer_index(const InspectedValue& value, std::uint64_t count) const {
            const auto kind = value.raw.type < adapter.image_->types.size()
                ? adapter.image_->types[value.raw.type].kind : nvr::TypeKind::Void;
            // A literal of an image without an integer type of its width has
            // no type index; its text says it is an integer.
            const auto& shown = value.raw.text;
            const bool literal = value.raw.type == nvr::absent && !shown.empty() &&
                                 std::ranges::all_of(shown, [](char c) { return (c >= '0' && c <= '9') || c == '-'; });
            if (!value.elements.empty() ||
                (kind != nvr::TypeKind::Signed && kind != nvr::TypeKind::Unsigned && !literal))
                throw std::runtime_error("an index must be an integer, not " + value.raw.text);
            std::uint64_t index = 0;
            const auto& text = value.raw.text;
            const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), index);
            if (error != std::errc{} || end != text.data() + text.size() || index >= count)
                throw std::runtime_error("debug index " + text + " is out of bounds");
            return index;
        }
        InspectedValue boolean(bool value) const {
            return {{type(nvr::TypeKind::Bool), value ? 1U : 0U, true, value ? "true" : "false", 0}};
        }
        bool truth(const InspectedValue& value) const {
            if (value.raw.text == "true") return true;
            if (value.raw.text == "false") return false;
            throw std::runtime_error("Boolean operand required");
        }
        // The stored field `field` of the object `value`, read without
        // calling a getter.
        InspectedValue stored_field(const InspectedValue& value, const std::string& field) const {
            const auto& raw = value.raw;
            if (raw.layout == nvr::absent || !adapter.names_ || raw.layout >= adapter.names_->fields.size())
                throw std::runtime_error("only direct object storage can be inspected; getters are not evaluated");
            const WordNames names = adapter.names_->fields[raw.layout];
            // A getter runs program code, which the evaluator never does;
            // the storage behind it is not the field's value.
            auto found = std::ranges::find(names, field);
            if (found == names.end()) found = std::ranges::find(names, field + std::string(char_marker));
            if (found == names.end())
                found = std::ranges::find_if(names, [&](const std::string& name) {
                    const auto marked = characters_marked(name);
                    return marked && std::string_view(name).substr(0, marked->first) == field;
                });
            const bool marked = found == names.end();
            if (marked) found = std::ranges::find(names, field + std::string(any_marker));
            if (found == names.end()) found = std::ranges::find(names, field + std::string(optional_marker));
            const auto index = static_cast<std::size_t>(found - names.begin());
            const auto refuse = [&] {
                throw std::runtime_error("the field '" + field + "' is read through its getter, which a debug "
                                         "expression does not call");
            };
            if (found != names.end() && adapter.getter_reads_.contains({raw.layout, static_cast<std::uint32_t>(index)}))
                refuse();
            if (raw.layout < adapter.names_->layouts.size()) {
                const auto& layout = adapter.names_->layouts[raw.layout];
                if (adapter.getters_.contains(layout + "." + field) ||
                    std::ranges::find(adapter.names_->functions, layout + ".$get_" + field) !=
                        adapter.names_->functions.end())
                    refuse();
            }
            // A record field, or a `T?` of one, is the words its descriptor
            // names, before the optional its words are named as.
            for (std::size_t i = 0; adapter.records_ && i < names.size(); ++i) {
                if (names[i].substr(0, names[i].find('.')) != field) continue;
                const auto* record = adapter.record_at(nvr::RecordPlace::Field, raw.layout, i);
                if (!record) continue;
                const auto [low, high] = adapter.record_span(*record);
                const auto words = adapter.execution_->debug_children(raw.type, raw.bits, low, high - low);
                const auto listed = adapter.record_words(words, *record, low);
                if (!listed) throw std::runtime_error("field is not initialized");
                return adapter.record_value(*listed, record->record, record->optional,
                                            adapter.record_characters(names, *record));
            }
            if (found == names.end()) throw std::runtime_error("unknown stored field: " + field);
            const auto values = adapter.execution_->debug_children(
                raw.type, raw.bits, index, marked ? std::min<std::size_t>(names.size() - index, 1000) : 2);
            const auto tail = names.subspan(index);
            const auto width = marked ? adapter.group_width(tail, values.size(), [&](auto i) { return values[i].type; }) : 0;
            if (marked && width == 0) throw std::runtime_error("unknown stored field: " + field);
            if (values.empty()) throw std::runtime_error("field is not initialized");
            auto result = adapter.inspect(values, tail, width);
            if (!result.raw.initialized) throw std::runtime_error("field is not initialized");
            return result;
        }
        // `identifier` as a moved local of the generator whose `$resume`
        // runs in this frame, or nothing.
        std::optional<InspectedValue> generator_local(const std::string& identifier) const {
            if (!adapter.names_) return std::nullopt;
            const auto& f = adapter.snapshot_.threads.at(frame.thread).frames.at(frame.frame);
            if (f.function >= adapter.names_->slots.size()) return std::nullopt;
            std::optional<InspectedValue> receiver;
            const WordNames slot_names = adapter.names_->slots[f.function];
            const DebugWords slots = f.slots;
            adapter.bindings(slot_names, slots.size(), [&](auto i) { return slots[i].type; },
                             [&](std::size_t i, std::string_view name, std::size_t width) {
                if (name == "this" && !receiver) receiver = adapter.inspect(slots.subspan(i), slot_names.subspan(i), width);
            });
            if (!receiver || !receiver->raw.initialized || receiver->raw.layout == nvr::absent ||
                receiver->raw.layout >= adapter.names_->fields.size()) return std::nullopt;
            const auto suffix = ":" + identifier;
            for (const auto& field : adapter.names_->fields[receiver->raw.layout])
                if (field.starts_with("$local") && field.ends_with(suffix) &&
                    field.find(':') == field.size() - suffix.size())
                    return stored_field(*receiver, field);
            return std::nullopt;
        }
        // A record local is the slots its descriptor names; the last
        // initialized binding of the name, as for a shadow.
        std::optional<InspectedValue> record_local(const std::string& identifier) const {
            const auto& f = adapter.snapshot_.threads.at(frame.thread).frames.at(frame.frame);
            if (!adapter.records_ || !adapter.names_ || f.function >= adapter.names_->slots.size()) return std::nullopt;
            const WordNames names = adapter.names_->slots[f.function];
            const DebugWords slots = f.slots;
            std::optional<InspectedValue> found;
            for (std::size_t i = 0; i < names.size() && i < slots.size(); ++i) {
                if (names[i].substr(0, names[i].find('.')) != identifier) continue;
                const auto* record = adapter.record_at(nvr::RecordPlace::Slot, f.function, i);
                const auto listed = record ? adapter.record_words(slots, *record) : std::nullopt;
                if (!listed) continue;
                auto value = adapter.record_value(*listed, record->record, record->optional,
                                                  adapter.record_characters(names, *record));
                if (!found || value.raw.initialized) found = std::move(value);
            }
            if (found && !found->raw.initialized) throw std::runtime_error(identifier + " is not initialized");
            return found;
        }
        // A tuple local is stored as one slot for each of its words, named
        // `pair.0`, `pair.1` and, for a tuple inside it, `pair.0.1`
        // (docs/Backend.md, Tuples and enums are words): the name reads them
        // back as a tuple, which an index reads.
        std::optional<InspectedValue> tuple_local(const std::string& identifier) const {
            const auto& f = adapter.snapshot_.threads.at(frame.thread).frames.at(frame.frame);
            if (!adapter.names_ || f.function >= adapter.names_->slots.size()) return std::nullopt;
            const WordNames names = adapter.names_->slots[f.function];
            const DebugWords slots = f.slots;
            std::map<std::vector<std::size_t>, InspectedValue> leaves;
            const auto prefix = identifier + ".";
            adapter.bindings(names, slots.size(), [&](auto i) { return slots[i].type; },
                             [&](std::size_t i, std::string_view name, std::size_t width) {
                if (!name.starts_with(prefix)) return;
                std::vector<std::size_t> path;
                for (auto rest = name.substr(prefix.size());;) {
                    const auto dot = rest.find('.');
                    const auto part = rest.substr(0, dot);
                    std::size_t index = 0;
                    const auto [end, error] = std::from_chars(part.data(), part.data() + part.size(), index);
                    if (part.empty() || error != std::errc{} || end != part.data() + part.size()) return;
                    path.push_back(index);
                    if (dot == std::string_view::npos) break;
                    rest = rest.substr(dot + 1);
                }
                // A later assigned shadow occupies later slots.
                auto item = adapter.inspect(slots.subspan(i), names.subspan(i), width);
                const auto found = leaves.find(path);
                if (found == leaves.end()) leaves.emplace(std::move(path), std::move(item));
                else if (item.raw.initialized) found->second = std::move(item);
            });
            if (leaves.empty()) return std::nullopt;
            const auto build = [&](auto& self, const std::vector<std::size_t>& at) -> InspectedValue {
                if (const auto leaf = leaves.find(at); leaf != leaves.end()) {
                    if (!leaf->second.raw.initialized) throw std::runtime_error(identifier + " is not initialized");
                    return leaf->second;
                }
                std::vector<InspectedValue> elements;
                for (std::size_t index = 0;; ++index) {
                    auto next = at;
                    next.push_back(index);
                    const auto below = leaves.lower_bound(next);
                    if (below == leaves.end() || below->first.size() < next.size() ||
                        !std::equal(next.begin(), next.end(), below->first.begin()))
                        break;
                    elements.push_back(self(self, next));
                }
                if (elements.empty()) throw std::runtime_error("unknown variable: " + identifier);
                std::string shown = "(";
                for (std::size_t i = 0; i < elements.size(); ++i) shown += (i ? ", " : "") + elements[i].raw.text;
                shown += elements.size() == 1 ? ",)" : ")";
                InspectedValue tuple{{type(nvr::TypeKind::Aggregate), 0, true, std::move(shown), 0}};
                tuple.elements = std::move(elements);
                return tuple;
            };
            return build(build, {});
        }
        InspectedValue lookup(const std::string& identifier) const {
            const auto& f = adapter.snapshot_.threads.at(frame.thread).frames.at(frame.frame);
            // A record, or a `T?` of one, is read through its descriptor
            // first, as the variables view shows it, and not as the optional
            // its words are named as.
            if (auto record = record_local(identifier)) return std::move(*record);
            std::optional<InspectedValue> found;
            if (adapter.names_ && f.function < adapter.names_->slots.size()) {
                const WordNames names = adapter.names_->slots[f.function];
                const DebugWords slots = f.slots;
                adapter.bindings(names, slots.size(), [&](auto i) { return slots[i].type; },
                                 [&](std::size_t i, std::string_view name, std::size_t width) {
                    if (name != identifier) return;
                    // A later assigned shadow occupies a later slot.
                    auto item = adapter.inspect(slots.subspan(i), names.subspan(i), width);
                    if (!found || item.raw.initialized) found = std::move(item);
                });
            }
            if (found) {
                if (!found->raw.initialized) throw std::runtime_error(identifier + " is not initialized");
                return *found;
            }
            if (auto tuple = tuple_local(identifier)) return std::move(*tuple);
            // A local of a generator body whose scope contains a `yield`
            // lives in the generator's state as `$local<M>:<name>`
            // (docs/design/Lifetime030.md, Lowering): in its `$resume`
            // frame the name reads that field of `this`.
            if (const auto moved = generator_local(identifier)) return *moved;
            if (adapter.names_) {
                const auto suffix = "." + identifier;
                const WordNames names = adapter.names_->globals;
                const DebugWords globals = adapter.snapshot_.globals;
                adapter.bindings(names, globals.size(), [&](auto i) { return globals[i].type; },
                                 [&](std::size_t i, std::string_view global, std::size_t width) {
                    if (global == identifier || global.ends_with(suffix)) {
                        if (found) throw std::runtime_error("global name is ambiguous: " + identifier);
                        found = adapter.inspect(globals.subspan(i), names.subspan(i), width);
                    }
                });
            }
            if (!found) throw std::runtime_error("unknown variable: " + identifier);
            if (!found->raw.initialized) throw std::runtime_error(identifier + " is not initialized");
            return *found;
        }
        InspectedValue primary() {
            if (++depth > 32) throw std::runtime_error("debug expression nesting limit exceeded");
            InspectedValue result;
            // A tuple written in parentheses (docs/lang/Types.md, Tuples):
            // its elements, which an index reads.
            if (take("(")) {
                if (take(")")) throw std::runtime_error("'()' is not a value");
                result = expression();
                if (take(",")) {
                    std::vector<InspectedValue> elements{std::move(result)};
                    while (!take(")")) {
                        elements.push_back(expression());
                        if (!take(",")) {
                            if (!take(")")) throw std::runtime_error("expected ')'");
                            break;
                        }
                    }
                    std::string shown = "(";
                    for (std::size_t i = 0; i < elements.size(); ++i)
                        shown += (i ? ", " : "") + elements[i].raw.text;
                    shown += elements.size() == 1 ? ",)" : ")";
                    result = {{type(nvr::TypeKind::Aggregate), 0, true, std::move(shown), 0}};
                    result.elements = std::move(elements);
                } else if (!take(")")) throw std::runtime_error("expected ')'");
            } else if (keyword("if")) {
                // The value `if (c) a else b` (docs/lang/CoreLanguage.md,
                // Conditional values): the arm not taken is read for its
                // syntax only, and each arm extends as far right as it can.
                if (!take("(")) throw std::runtime_error("expected '(' after 'if'");
                const auto condition = expression();
                if (!take(")")) throw std::runtime_error("expected ')'");
                const bool parent = evaluating;
                const bool chosen = parent && truth(condition);
                evaluating = parent && chosen;
                auto taken = expression();
                if (!keyword("else")) {
                    // Name what stands where `else` was expected: a call,
                    // which the evaluator never makes, or another token.
                    space();
                    if (position == input.size()) throw std::runtime_error("an 'if' value needs 'else' and a value");
                    if (input[position] == '(')
                        throw std::runtime_error("'(' after a value in an 'if' value: a debug expression calls "
                                                 "nothing");
                    auto end = position + 1;
                    if (word_char(input[position]))
                        while (end < input.size() && word_char(input[end])) ++end;
                    throw std::runtime_error("unexpected '" + std::string(input.substr(position, end - position)) +
                                             "' in an 'if' value, where 'else' and a value are expected");
                }
                evaluating = parent && !chosen;
                auto other = expression();
                evaluating = parent;
                result = !parent ? boolean(false) : chosen ? std::move(taken) : std::move(other);
            } else if (space(), input.substr(position, 2) == "$\"") {
                throw std::runtime_error("an interpolated string is not evaluated in a debug expression");
            } else if (space(), position < input.size() && input[position] == '"') {
                // A string literal; an interpolated one would evaluate its holes.
                auto close = position + 1;
                while (close < input.size() && input[close] != '"') close += input[close] == '\\' ? 2 : 1;
                const auto literal = input.substr(position, std::min(close + 1, input.size()) - position);
                std::vector<Token> tokens;
                try {
                    tokens = lex(literal, "<expression>");
                } catch (const Diagnostic&) {
                }
                if (tokens.size() != 2 || tokens.front().kind != TokenKind::String)
                    throw std::runtime_error("invalid string literal");
                if (tokens.front().parts)
                    throw std::runtime_error("an interpolated string is not evaluated in a debug expression");
                position += literal.size();
                result = text(decode_string_literal(literal));
            } else {
                space();
                const bool byte = position + 1 < input.size() && input[position] == 'b' && input[position + 1] == '\'';
                if (position < input.size() && (input[position] == '\'' || byte)) {
                    // A byte literal b'A' is the integer of its byte
                    // (docs/lang/CoreLanguage.md); the lexer checks it, and
                    // a character literal is reported. Through the closing quote; an
                    // escape's next byte never closes it, so '\'' ends at
                    // its third quote.
                    auto close = position + (byte ? 2 : 1);
                    if (close < input.size() && input[close] == '\\') close += 2;
                    while (close < input.size() && input[close] != '\'') ++close;
                    const auto width = std::min(close + 1, input.size()) - position;
                    const auto literal = input.substr(position, width);
                    std::vector<Token> tokens;
                    try {
                        tokens = lex(literal, "<expression>");
                    } catch (const Diagnostic&) {
                    }
                    if (tokens.size() != 2 || !(is_character_literal(tokens.front()) || is_byte_literal(tokens.front())))
                        throw std::runtime_error("invalid character literal");
                    position += width;
                    if (!byte) {
                        // A `char`, which the image stores as its code
                        // point, one uint32 word.
                        const auto value = decode_scalar_literal(literal);
                        result = character_value({type(nvr::TypeKind::Unsigned, 32), value, true, "", 0});
                    } else {
                        // A `byte`, which the image stores as uint8.
                        const auto value = decode_character_literal(literal);
                        result = {{type(nvr::TypeKind::Unsigned, 8), value, true, std::to_string(value), 0}};
                    }
                } else if (position < input.size() && ((input[position] >= '0' && input[position] <= '9') || input[position] == '-')) {
                    const auto start = position;
                    if (input[position] == '-') ++position;
                    while (position < input.size() && input[position] >= '0' && input[position] <= '9') ++position;
                    const auto digits = input.substr(start, position - start);
                    if (digits.starts_with('-')) {
                        std::int64_t value = 0;
                        const auto [end, error] = std::from_chars(digits.data(), digits.data() + digits.size(), value);
                        if (error != std::errc{} || end != digits.data() + digits.size()) throw std::runtime_error("invalid signed integer literal");
                        result = {{type(nvr::TypeKind::Signed, 64), static_cast<std::uint64_t>(value), true, std::string(digits), 0}};
                    } else {
                        std::uint64_t value = 0;
                        const auto [end, error] = std::from_chars(digits.data(), digits.data() + digits.size(), value);
                        if (error != std::errc{} || end != digits.data() + digits.size()) throw std::runtime_error("invalid unsigned integer literal");
                        result = {{type(nvr::TypeKind::Unsigned, 64), value, true, std::string(digits), 0}};
                    }
                } else {
                    const auto identifier = name();
                    if (identifier == "true" || identifier == "false") result = boolean(identifier == "true");
                    else result = evaluating ? lookup(identifier) : boolean(false);
                }
            }
            for (;;) {
                if (at_operator("..")) break;
                const bool tuple = !result.elements.empty();
                if (tuple && take(".")) throw std::runtime_error("a tuple has no fields; index it, as in t[0]");
                if (tuple && take("[")) {
                    const auto index_value = expression();
                    if (!take("]")) throw std::runtime_error("expected ']'");
                    std::uint64_t index = 0;
                    if (evaluating) index = integer_index(index_value, result.elements.size());
                    // An element keeps its own elements, so that a tuple
                    // inside a tuple is indexed in turn.
                    result = evaluating ? InspectedValue(result.elements[static_cast<std::size_t>(index)]) : boolean(false);
                } else if (take(".")) {
                    const auto field = name();
                    if (!evaluating) continue;
                    const auto& raw = result.raw;
                    const auto kind = raw.type < adapter.image_->types.size()
                        ? adapter.image_->types[raw.type].kind : nvr::TypeKind::Void;
                    if (field == "length" && (kind == nvr::TypeKind::Array || kind == nvr::TypeKind::List || kind == nvr::TypeKind::Bytes)) {
                        result = {{type(nvr::TypeKind::Unsigned, 64), raw.children, true, std::to_string(raw.children), 0}};
                        continue;
                    }
                    if (result.record) {
                        // A record's component, by name.
                        const auto component = std::ranges::find(result.members, field,
                                                                  &InspectedMember::first);
                        if (component == result.members.end())
                            throw std::runtime_error(result.type + " has no component " + field);
                        result = InspectedValue(component->second);
                        continue;
                    }
                    result = stored_field(result, field);
                } else if (take("[")) {
                    const auto index_value = expression();
                    if (!take("]")) throw std::runtime_error("expected ']'");
                    if (!evaluating) continue;
                    const auto index = integer_index(index_value, result.raw.children);
                    const auto values = adapter.execution_->debug_children(result.raw.type, result.raw.bits, static_cast<std::size_t>(index), 1);
                    if (values.empty() || !values.front().initialized) throw std::runtime_error("element is not initialized");
                    if (auto element = adapter.element_record(values.front(), result.characters))
                        result = std::move(*element);
                    else result = adapter.element(values.front(), result.characters);
                } else break;
            }
            --depth;
            return result;
        }
        InspectedValue unary() {
            if (take("!")) {
                const auto operand = unary();
                return boolean(evaluating && !truth(operand));
            }
            // `&` marks a place bound as a reference, only where a reference
            // is bound (docs/lang/Types.md, Primitive references); a debug
            // expression binds none.
            if (at_operator("&", "&&"))
                throw std::runtime_error("'&' marks a place bound as a reference, which a debug expression never "
                                         "binds; write the place without it");
            return primary();
        }
        // `+` joins two strings (docs/lang/CoreLanguage.md, String chains);
        // arithmetic is not evaluated, and `..` makes ranges only.
        InspectedValue additive() {
            auto result = unary();
            for (;;) {
                if (at_operator("..")) {
                    take("..");
                    if (at_operator("=")) throw std::runtime_error("assignments are disabled in a debug expression");
                    const auto right = unary();
                    if (evaluating && (is_text(result) || is_text(right)))
                        throw std::runtime_error("the string chain '..' is retired; join strings with '+'");
                    throw std::runtime_error("a range is not evaluated in a debug expression");
                }
                if (!at_operator("+", "++") || at_operator("+=")) return result;
                take("+");
                const auto right = unary();
                if (!evaluating) continue;
                if (!is_text(result) || !is_text(right))
                    throw std::runtime_error(is_text(result) || is_text(right)
                        ? "'+' joins a string only with a string"
                        : "arithmetic is not evaluated in a debug expression");
                const auto left_bytes = unquoted(result.raw), right_bytes = unquoted(right.raw);
                if (!left_bytes || !right_bytes)
                    throw std::runtime_error("a string shown shortened, or held in a storage region, is not joined "
                                             "in a debug expression");
                result = text(*left_bytes + *right_bytes);
            }
        }
        // An expression of the debugger's subset. The conditional operator
        // `c ? a : b` is retired for `if (c) a else b`.
        InspectedValue expression() {
            auto result = logical_or();
            if (at_operator("?", "?.") && !at_operator("??"))
                throw std::runtime_error("the conditional operator 'c ? a : b' is retired; write 'if (c) a else b'");
            return result;
        }
        InspectedValue comparison() {
            auto left = additive();
            std::string_view op;
            for (auto candidate : {std::string_view("==="), std::string_view("!=="), std::string_view("=="),
                                   std::string_view("!="), std::string_view("<="), std::string_view(">="),
                                   std::string_view("<"), std::string_view(">")})
                if (take(candidate)) { op = candidate; break; }
            if (op.empty()) return left;
            const auto right = additive();
            if (!evaluating) return boolean(false);
            // Equality as the language defines it (docs/lang/Types.md,
            // Equality): `===` and `!==` compare two class or interface
            // references by identity; `==` and `!=` on them call `equals`,
            // which a debug expression does not run, so it refuses them
            // rather than compare the references.
            const auto reference = [&](const InspectedValue& value) {
                return value.raw.type < adapter.image_->types.size() &&
                       adapter.image_->types[value.raw.type].kind == nvr::TypeKind::Object;
            };
            if (op == "===" || op == "!==") {
                if (!reference(left) || !reference(right))
                    throw std::runtime_error("'" + std::string(op) + "' compares class and interface references only");
                return boolean((left.raw.bits == right.raw.bits) == (op == "==="));
            }
            if ((op == "==" || op == "!=") && (reference(left) || reference(right)))
                throw std::runtime_error("'" + std::string(op) + "' on a class or interface reference calls 'equals', "
                                         "which a debug expression does not call; '" +
                                         (op == "==" ? "===" : "!==") + "' compares the references");
            // Exact decimal integer comparison without floating conversion:
            // this remains precise for uint64 even on hosts with 64-bit
            // long double. Boolean equality is handled separately.
            bool equal = false, less = false;
            // A char compares only with a char, as in the language: no
            // integer stands for a character (docs/lang/Types.md, Characters).
            if (left.character != right.character) {
                const auto named = [&](const InspectedValue& value) {
                    return value.character ? std::string("char") : adapter.type_name(value.raw);
                };
                throw std::runtime_error("'" + std::string(op) + "' compares a char only with a char, not " +
                                         named(left) + " with " + named(right) +
                                         "; write a character literal, or read the code point with 'as uint32' in "
                                         "the program");
            }
            if ((left.raw.text == "true" || left.raw.text == "false") && (right.raw.text == "true" || right.raw.text == "false")) {
                equal = truth(left) == truth(right); less = !truth(left) && truth(right);
            } else {
                const auto parse_integer = [](std::string_view text) {
                    bool negative = text.starts_with('-'); if (negative) text.remove_prefix(1);
                    std::uint64_t magnitude = 0;
                    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), magnitude);
                    if (error != std::errc{} || end != text.data() + text.size())
                        throw std::runtime_error("debug comparisons currently require integer or Boolean operands");
                    return std::pair{negative && magnitude != 0, magnitude};
                };
                // A character compares by its code point.
                const auto number = [](const InspectedValue& value) {
                    return value.character ? std::to_string(value.raw.bits) : value.raw.text;
                };
                const auto a = parse_integer(number(left)), b = parse_integer(number(right));
                equal = a == b;
                less = a.first != b.first ? a.first : a.first ? a.second > b.second : a.second < b.second;
            }
            return boolean(op == "==" ? equal : op == "!=" ? !equal : op == "<" ? less :
                           op == "<=" ? less || equal : op == ">" ? !less && !equal : !less);
        }
        InspectedValue logical_and() {
            auto result = comparison();
            while (take("&&")) {
                const bool parent = evaluating;
                const bool left = parent && truth(result);
                evaluating = parent && left;
                const auto right = comparison();
                evaluating = parent;
                result = boolean(parent && left && truth(right));
            }
            return result;
        }
        InspectedValue logical_or() {
            auto result = logical_and();
            while (take("||")) {
                const bool parent = evaluating;
                const bool left = parent && truth(result);
                evaluating = parent && !left;
                const auto right = logical_and();
                evaluating = parent;
                result = boolean(parent && (left || truth(right)));
            }
            return result;
        }
    };
    Parser parser{*this, text, selected};
    auto result = parser.expression();
    parser.space();
    if (parser.position != text.size()) throw std::runtime_error("unsupported debug expression; calls and assignments are disabled");
    return result;
}

Json Adapter::evaluate(const Json& arguments) {
    const auto value = expression(arguments["expression"].string(), find_frame(arguments));
    auto result = variable({}, value);
    result["result"] = result["value"];
    return result;
}

void Adapter::handle(const Json& request) {
    const auto command = request["command"].string();
    const auto& args = request["arguments"];
    if (command == "initialize") {
        response(request, Json{{"supportsConfigurationDoneRequest", true}, {"supportsConditionalBreakpoints", true},
            {"supportsHitConditionalBreakpoints", true}, {"supportsLogPoints", true},
            {"supportsEvaluateForHovers", true}, {"supportsTerminateRequest", true},
            {"supportsExceptionInfoRequest", true}, {"supportsLoadedSourcesRequest", true},
            {"supportsBreakpointLocationsRequest", true}, {"supportsValueFormattingOptions", false},
            {"supportsSetVariable", false}, {"supportsSetExpression", false},
            {"supportsStepBack", false}, {"supportsRestartRequest", false},
            {"exceptionBreakpointFilters", Json::Array{Json{{"filter", "traps"}, {"label", "Runtime traps"}, {"default", true}}}}});
    } else if (command == "launch") {
        launch(args);
        response(request);
        event("initialized");
    } else if (command == "attach") {
        throw std::runtime_error("attach is unavailable; launch a Neura source or .nvr image");
    } else if (command == "configurationDone") {
        if (!launched_) throw std::runtime_error("launch a program before configurationDone");
        if (configured_) throw std::runtime_error("configurationDone was already received");
        configured_ = true;
        response(request);
        worker_ = std::thread([this] { execute(); });
    } else if (command == "disconnect" || command == "terminate") {
        response(request);
        terminate();
        if (!worker_.joinable() && !configured_) event("terminated");
    } else if (command == "pause") {
        pause_.store(true);
        response(request);
    } else if (command == "neura/input") {
        if (!program_input_) throw std::runtime_error("no debuggee input is available");
        if (args["eof"].boolean()) program_input_->close_input();
        else program_input_->write(args["text"].string());
        response(request);
    } else if (command == "evaluate" && args["context"].string() == "repl" && args["expression"].string().starts_with(":input ")) {
        if (!program_input_) throw std::runtime_error("no debuggee input is available");
        program_input_->write(args["expression"].string().substr(7) + "\n");
        response(request, Json{{"result", "input sent"}, {"variablesReference", 0}});
    } else if (command == "source") {
        const auto reference = args["sourceReference"].integer(args["source"]["sourceReference"].integer());
        for (const auto& [label, item] : sources_) {
            (void)label;
            if (item.reference == reference && item.snapshot) {
                response(request, Json{{"content", item.snapshot->text()}, {"mimeType", "text/x-neura"}});
                return;
            }
        }
        throw std::runtime_error("compiled source snapshot is unavailable");
    } else if (command == "loadedSources") {
        Json sources = Json::Array{};
        std::set<std::string> seen;
        if (image_ && image_->source_map) for (const auto& at : *image_->source_map)
            if (seen.insert(at.path).second) sources.push_back(source(at));
        response(request, Json{{"sources", sources}});
    } else if (command == "setExceptionBreakpoints") {
        const std::lock_guard lock(mutex_);
        trap_stops_ = std::any_of(args["filters"].items().begin(), args["filters"].items().end(),
                                  [](const auto& filter) { return filter.string() == "traps"; });
        response(request, Json{{"breakpoints", Json::Array{}}});
    } else if (command == "setBreakpoints") {
        const std::lock_guard lock(mutex_);
        response(request, set_breakpoints(args));
    } else if (command == "breakpointLocations") {
        const std::lock_guard lock(mutex_);
        Json result = Json::Array{};
        const auto path = path_key(args["source"]["path"].string(), cwd_.empty() ? fs::current_path() : cwd_);
        const auto first = args["line"].integer(1), last = args["endLine"].integer(first);
        std::set<std::pair<unsigned, std::size_t>> seen;
        if (image_ && image_->source_map) for (const auto& at : *image_->source_map) {
            const auto found = sources_.find(at.path);
            if (found == sources_.end() || found->second.path != path || at.line < first || at.line > last) continue;
            std::size_t column = at.column;
            if (found->second.snapshot)
                column = utf16_column(found->second.snapshot->line_text(at.line - 1), at.column);
            if (seen.emplace(at.line, column).second) result.push_back(Json{{"line", at.line}, {"column", column}});
        }
        response(request, Json{{"breakpoints", result}});
    } else {
        const std::lock_guard lock(mutex_);
        if (command == "threads") {
            Json threads = Json::Array{};
            for (const auto& thread : snapshot_.threads)
                threads.push_back(Json{{"id", thread.id + 1}, {"name", "task " + std::to_string(thread.id) + " · " + thread.state}});
            if (threads.size() == 0 && launched_) threads.push_back(Json{{"id", 1}, {"name", "main task"}});
            response(request, Json{{"threads", threads}});
            return;
        }
        if (!stopped_) throw std::runtime_error("this request requires a stopped program");
        if (command == "continue" || command == "next" || command == "stepIn" || command == "stepOut") {
            const auto task = static_cast<std::uint64_t>(args["threadId"].integer(static_cast<std::int64_t>(current_position_.task + 1)) - 1);
            resume(command == "next" ? Step::Over : command == "stepIn" ? Step::Into : command == "stepOut" ? Step::Out : Step::Continue, task);
            response(request, command == "continue" ? Json{{"allThreadsContinued", true}} : Json::Object{});
            event("continued", Json{{"threadId", current_position_.task + 1}, {"allThreadsContinued", true}});
        } else if (command == "stackTrace") response(request, stack_trace(args));
        else if (command == "scopes") {
            const auto frame = find_frame(args);
            const auto locals = reference_sequence_++, globals = reference_sequence_++;
            variables_.emplace(locals, Variables{Variables::Kind::Locals, frame, {}});
            variables_.emplace(globals, Variables{Variables::Kind::Globals, frame, {}});
            response(request, Json{{"scopes", Json::Array{
                Json{{"name", "Locals"}, {"presentationHint", "locals"}, {"variablesReference", locals}, {"expensive", false}},
                Json{{"name", "Globals"}, {"presentationHint", "globals"}, {"variablesReference", globals}, {"expensive", false}}}}});
        } else if (command == "variables") response(request, variables(args));
        else if (command == "evaluate") response(request, evaluate(args));
        else if (command == "exceptionInfo") {
            if (!trap_) throw std::runtime_error("the program is not stopped on a trap");
            response(request, Json{{"exceptionId", nvm::describe(trap_->kind)},
                {"description", trap_text(*trap_)}, {"breakMode", "unhandled"},
                {"details", Json{{"message", trap_->detail}, {"typeName", nvm::describe(trap_->kind)}}}});
        } else throw std::runtime_error("unsupported debug request: " + command);
    }
}

} // namespace

int run_debug(std::istream& input, std::ostream& output, const std::filesystem::path& executable) {
#ifdef _WIN32
    if (&input == &std::cin) require_binary_stdio({0});
    if (&output == &std::cout) require_binary_stdio({1});
#endif
    return Adapter(input, output, executable).run();
}

} // namespace neura::tooling
