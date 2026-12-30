// The standard host providers of neura run and neura test: argument checks,
// error codes, capability denial and path prefixes, partial I/O, ID limits,
// release of files and sockets when a run ends, and the trace file format
// with record and replay of library programs.

#include "backend/converter.hpp"
#include "cli/source_loader.hpp"
#include "fixtures.hpp"
#include "nvm/app_services.hpp"
#include "nvm/driver.hpp"
#include "nvm/dtls_internal.hpp"
#include "nvm/tls_internal.hpp"
#ifdef NEURA_NVM_TLS
#include "nvm/tls_material.hpp"
#endif
#include "nvm/generation_internal.hpp"
#include "nvm/secret_services.hpp"
#include "nvm/sql_services.hpp"
#include "nvm/provider_internal.hpp"
#include "nvm/providers.hpp"
#include "nvm/trace.hpp"
#include "nvm/trace_file.hpp"
#include "nvm/credential_headers.hpp"
#include "server/page_render.hpp"
#ifdef NEURA_HAS_SQL
#include "server/sessions.hpp"
#include "sql/sql_engine.hpp"
#include "sql/sql_providers.hpp"
#include <sqlite3.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <iostream>
#include <memory>
#include <optional>
#include <thread>
#include <vector>

#ifndef _WIN32
#ifdef NEURA_NVM_TLS
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/quic.h>
#include <openssl/ssl.h>
#endif
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/wait.h>
#ifdef __linux__
#include <linux/magic.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#endif
#include <unistd.h>
#else
#include <process.h>
#endif

namespace neura::testing {
namespace {

// The helpers above the platform guard below are used by the tests at the end
// of this file, which every platform compiles.

using nvm::HostCompletion;
using nvm::HostValue;

// The standard services with in-memory console streams.
struct Host {
    nvm::StringSink output;
    nvm::StringSink error;
    nvm::StringSource input;
    nvm::ConsoleWriteLine console{output};
    nvm::StandardServices services;
    nvm::HostRegistry registry;

    explicit Host(nvm::Capabilities capabilities, std::string input_text = {},
                  std::optional<std::size_t> output_capacity = std::nullopt)
        : output(output_capacity ? nvm::StringSink(*output_capacity) : nvm::StringSink()),
          input(std::move(input_text), 3), services(output, error, input, std::move(capabilities)) {
        registry.add(console);
        services.register_all(registry);
    }

    HostCompletion call(std::string_view name, std::vector<HostValue> arguments, std::uint32_t version = 1) {
        auto* service = registry.find(name, version);
        if (service == nullptr) fail("no service " + std::string(name));
        return service->invoke(nvm::HostRequest{0, 0, std::move(arguments)});
    }
};

// This process's id, which keeps the directories of concurrent runs apart.
auto process_id() {
#ifdef _WIN32
    return _getpid();
#else
    return ::getpid();
#endif
}

// Where a test's Unix socket paths go. A socket address holds 103 bytes of
// path on macOS, and the temporary directory of a macOS user is some 60 bytes
// below the root, which leaves too little for the paths of the grant tests.
fs::path short_temporary_root() {
#ifdef __APPLE__
    return "/tmp";
#else
    return fs::temp_directory_path();
#endif
}

// A fresh directory below the system temporary directory, or below `root`,
// removed with everything in it when the test ends.
class TemporaryDirectory {
public:
    explicit TemporaryDirectory(std::string_view name, const fs::path& root = fs::temp_directory_path()) {
        path_ = root / ("neura-host-" + std::string(name) + "-" + std::to_string(process_id()));
        fs::remove_all(path_);
        fs::create_directories(path_);
        path_ = fs::canonical(path_);
    }
    ~TemporaryDirectory() {
        std::error_code ignored;
        fs::remove_all(path_, ignored);
    }
    const fs::path& path() const { return path_; }
    std::string operator/(std::string_view child) const { return (path_ / child).string(); }

private:
    fs::path path_;
};

std::string read_text_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void write_text_file(const fs::path& path, std::string_view contents) {
    std::ofstream out(path, std::ios::binary);
    out << contents;
}

// Builds a program with the installed standard library from the source tree.
nvr::Image build_with_library(const Environment& environment, const fs::path& file) {
    const auto canonical = fs::canonical(file);
    auto program = neura::lower(
        neura::read_sources({canonical}, {canonical.parent_path()}, environment.source_dir / "stdlib"));
    return nvr::load(nvr::encode(backend::build(std::move(program), {}).image));
}

#ifndef _WIN32

namespace host_error = nvm::host_error;

HostValue text(std::string value) { return HostValue{0, std::move(value), {}}; }
HostValue bytes(std::string value) { return text(std::move(value)); }
HostValue i32(std::int32_t value) { return HostValue{static_cast<std::uint32_t>(value), {}, {}}; }
HostValue i64(std::int64_t value) { return HostValue{static_cast<std::uint64_t>(value), {}, {}}; }

// The whole number CMake gives each test for a slower machine
// (NEURA_TEST_TIMEOUT_SCALE; docs/ContinuousIntegration.md, "Time limits").
[[maybe_unused]] std::int64_t timeout_scale() {
    const char* text = std::getenv("NEURA_TEST_TIMEOUT_SCALE");
    const auto value = text ? std::atoll(text) : 1;
    return value >= 1 ? static_cast<std::int64_t>(value) : 1;
}
HostValue boolean(bool value) { return HostValue{value ? 1u : 0u, {}, {}}; }

std::int32_t as_i32(const HostValue& value) { return static_cast<std::int32_t>(static_cast<std::uint32_t>(value.bits)); }
std::int64_t as_i64(const HostValue& value) { return static_cast<std::int64_t>(value.bits); }

nvm::Capabilities everything() {
    nvm::Capabilities capabilities;
    capabilities.fs = capabilities.net = capabilities.env = capabilities.clock = capabilities.entropy = true;
    capabilities.raw = true;
    return capabilities;
}

void expect_ok(const HostCompletion& completion, std::string_view what,
               std::source_location where = std::source_location::current()) {
    if (!completion.success) {
        fail(std::string(what) + ": expected success, got error " + std::to_string(completion.value.bits), where);
    }
}

void expect_error(const HostCompletion& completion, std::uint32_t code, std::string_view what,
                  std::source_location where = std::source_location::current()) {
    if (completion.success) fail(std::string(what) + ": expected error " + std::to_string(code), where);
    if (completion.value.bits != code) {
        fail(std::string(what) + ": expected error " + std::to_string(code) + ", got " +
                 std::to_string(completion.value.bits),
             where);
    }
}

// The system libraries the native interop tests open by name. macOS has no
// libc.so.6 or libm.so.6: libSystem provides both, and dyld resolves the name.
#ifdef __APPLE__
constexpr const char* c_library = "/usr/lib/libSystem.B.dylib";
constexpr const char* math_library = "/usr/lib/libSystem.B.dylib";
#else
constexpr const char* c_library = "libc.so.6";
constexpr const char* math_library = "libm.so.6";
#endif

// The number of open file descriptors of this process.
std::size_t open_descriptors() {
    std::size_t count = 0;
    // Linux lists them in procfs; macOS has no procfs, and /dev/fd lists the
    // process's descriptors. Either listing includes the descriptor of the
    // directory being read, which a difference between two counts cancels.
#ifdef __APPLE__
    constexpr const char* descriptor_directory = "/dev/fd";
#else
    constexpr const char* descriptor_directory = "/proc/self/fd";
#endif
    for ([[maybe_unused]] const auto& entry : fs::directory_iterator(descriptor_directory)) ++count;
    return count;
}

NEURA_TEST(host, console_write_counts_partial_writes) {
    Host host({}, {}, 5);
    auto written = host.call("neura.console.write", {i32(1), bytes("abcdefgh")});
    expect_ok(written, "partial write");
    check_equal(as_i32(written.value), 5, "bytes stored before the sink filled");
    expect_error(host.call("neura.console.write", {i32(1), bytes("gh")}), host_error::other, "full sink");
    check_equal(host.output.contents(), std::string("abcde"), "stored prefix");
    expect_ok(host.call("neura.console.write", {i32(1), bytes("")}), "empty write");
    check_equal(as_i32(host.call("neura.console.write", {i32(2), bytes("err")}).value), 3, "error stream");
    check_equal(host.error.contents(), std::string("err"), "error stream contents");
    expect_error(host.call("neura.console.write", {i32(0), bytes("x")}), host_error::invalid_input, "stream 0");
    expect_error(host.call("neura.console.write", {i32(3), bytes("x")}), host_error::invalid_input, "stream 3");
}

// The services of every request write each answer over the last one
// (HostService::answer). Nothing of that one may decide or show in the next.
NEURA_TEST(host, application_answers_replace_the_answer_before) {
    struct Exchange final : nvm::ServerExchange {
        std::uint32_t code = 0;
        std::string chunk;
        std::optional<nvm::ServerRequest> assigned;
        bool viewed = false; // As the server host does: next() is not asked then.
        std::optional<nvm::ServerRequest> next() override { return assigned; }
        std::optional<nvm::ServerRequestView> peek_next() override {
            if (!viewed || !assigned) return std::nullopt;
            return nvm::ServerRequestView(*assigned);
        }
        std::uint32_t read_body(std::size_t max, std::string& out) override {
            out = chunk.substr(0, max);
            return code;
        }
        std::uint32_t respond(std::uint32_t, const nvm::HeaderPairs&, std::string_view, bool) override { return 0; }
        std::uint32_t write_body(std::string_view) override { return 0; }
        std::uint32_t close_body() override { return 0; }
        std::optional<std::string> config(std::string_view key) override {
            if (key == "long") return std::string(100, 'x');
            if (key == "empty") return std::string();
            if (key == "invalid") return std::string("\xff");
            return std::nullopt;
        }
        std::uint32_t session(nvm::SessionOperation, std::string_view, std::string_view, std::string&) override { return 0; }
        void log(std::uint32_t, std::string_view, const nvm::HeaderPairs&) override {}
        std::uint32_t metric(std::string_view, std::uint32_t, std::int64_t) override { return 0; }
    } exchange;
    nvm::ApplicationServices services(&exchange, true, true);
    nvm::HostRegistry registry;
    services.register_all(registry);
    const std::function<bool(const HostValue&, const HostValue&)> same = [&](const HostValue& a, const HostValue& b) {
        return a.bits == b.bits && a.bytes == b.bytes &&
               std::equal(a.elements.begin(), a.elements.end(), b.elements.begin(), b.elements.end(), same);
    };
    const auto answered = [&](const char* name, HostValue argument, HostCompletion& kept, bool success, const std::string& label) {
        auto* service = registry.find(name, 1);
        check(service != nullptr, name);
        nvm::HostRequest request;
        request.arguments.push_back(std::move(argument));
        const auto fresh = service->invoke(request);
        service->answer(request, kept);
        check_equal(fresh.success, success, label + ": a fresh answer");
        check_equal(kept.success, fresh.success, label + ": success");
        check(!kept.exit_status, label + ": no exit");
        check(same(kept.value, fresh.value), label + ": the value");
    };

    // From an answer in which everything is set, as no service gives it.
    HostCompletion dirty = HostCompletion::terminate(3);
    dirty.value = {9, "old", {bytes("older"), i32(4)}};
    auto config = dirty;
    for (const std::string key : {"long", "missing", "empty", "invalid", "long", "empty"}) {
        answered("neura.app.config", text(key), config, key != "invalid", "config " + key);
        if (config.success) {
            check_equal(config.value.elements.at(0).bits, std::uint64_t{key != "missing"}, "config present");
            check_equal(config.value.elements.at(1).bytes, key == "long" ? std::string(100, 'x') : std::string(),
                        "config contents");
        }
    }
    nvm::ServerRequest assigned;
    assigned.headers = {{"a", "1"}, {"b", ""}};
    auto kept = dirty;
    const auto next = [&](bool success, const std::string& label) {
        // A request is assigned once, so each answer needs its own.
        nvm::HostRequest request;
        services.reset(&exchange, true, true);
        const auto fresh = registry.find("neura.http.server.next", 1)->invoke(request);
        services.reset(&exchange, true, true);
        registry.find("neura.http.server.next", 1)->answer(request, kept);
        check_equal(fresh.success, success, label + ": a fresh answer");
        check(kept.success == fresh.success && !kept.exit_status && same(kept.value, fresh.value), label);
    };
    for (const bool viewed : {false, true}) {
        const std::string how = viewed ? ", viewed" : ", moved";
        exchange.viewed = viewed;
        exchange.assigned.reset();
        kept = dirty;
        next(false, "no request" + how);
        exchange.assigned = assigned;
        next(true, "a request after a failure" + how);
        exchange.assigned->headers.pop_back();
        next(true, "a request with fewer headers than the one before" + how);
        exchange.assigned->headers.clear();
        next(true, "a request without headers after one with some" + how);
        exchange.assigned->target = "\xff";
        next(false, "a request that is not text" + how);
    }

    kept = dirty;
    exchange.chunk = "a chunk of the body";
    for (const std::uint32_t code : {0U, 7U, 0U, 0U, 5U, 5U, 0U}) {
        exchange.code = code;
        answered("neura.http.server.body.read", i32(100), kept, code == 0, "body.read with code " + std::to_string(code));
        if (code != 0) check_equal(kept.value.bits, std::uint64_t{code}, "the code of the failure");
        exchange.chunk.pop_back();
    }
    answered("neura.http.server.body.read", i32(0), kept, false, "body.read of nothing");
    exchange.chunk.clear();
    answered("neura.http.server.body.read", i32(100), kept, true, "the end of the body after a failure");
}

NEURA_TEST(host, console_read_serves_input_until_the_end) {
    Host host({}, "line\nmore");
    auto read = host.call("neura.console.read", {i32(100)});
    expect_ok(read, "read");
    // The test source hands out at most 3 bytes at a time.
    check_equal(read.value.bytes, std::string("lin"), "first chunk");
    check_equal(host.call("neura.console.read", {i32(2)}).value.bytes, std::string("e\n"), "bounded by max");
    check_equal(host.call("neura.console.read", {i32(100)}).value.bytes, std::string("mor"), "third chunk");
    check_equal(host.call("neura.console.read", {i32(100)}).value.bytes, std::string("e"), "last chunk");
    auto end = host.call("neura.console.read", {i32(100)});
    expect_ok(end, "end of input");
    check(end.value.bytes.empty(), "empty at the end of input");
    expect_error(host.call("neura.console.read", {i32(0)}), host_error::invalid_input, "max 0");
    expect_error(host.call("neura.console.read", {i32(-4)}), host_error::invalid_input, "negative max");
}

NEURA_TEST(host, ungranted_groups_return_capability_denied) {
    Host host({});
    const auto denied = [&](std::string_view name, std::vector<HostValue> arguments) {
        expect_error(host.call(name, std::move(arguments)), host_error::capability_denied, name);
    };
    denied("neura.env.get", {text("PATH")});
    denied("neura.clock.wall", {});
    denied("neura.clock.monotonic", {});
    denied("neura.clock.sleep", {i64(0)});
    denied("neura.entropy.fill", {i32(4)});
    denied("neura.fs.open", {text("x"), i32(0)});
    denied("neura.fs.read", {i64(1), i32(4)});
    denied("neura.fs.write", {i64(1), bytes("x")});
    denied("neura.fs.seek", {i64(1), i64(0), i32(0)});
    denied("neura.fs.close", {i64(1)});
    denied("neura.fs.stat", {text("."), boolean(true)});
    denied("neura.fs.list", {text(".")});
    denied("neura.fs.make_directory", {text("x")});
    denied("neura.fs.remove", {text("x"), boolean(false)});
    denied("neura.fs.rename", {text("x"), text("y")});
    denied("neura.net.connect", {text("127.0.0.1"), i32(9), i64(0)});
    denied("neura.net.listen", {text("127.0.0.1"), i32(0)});
    denied("neura.net.local_port", {i64(1)});
    denied("neura.net.accept", {i64(1)});
    expect_error(host.call("neura.net.accept", {i64(1)}, 3), host_error::capability_denied, "neura.net.accept v3");
    denied("neura.net.ebpf.prog_load", {i32(1), text("x"), text("GPL"), bytes(std::string(16, '\0'))});
    denied("neura.net.ebpf.map_create", {i32(0), text("x"), i32(4), i32(1)});
    denied("neura.net.ebpf.prog_attach", {i64(1), i32(1), text(""), i64(2)});
    denied("neura.net.ebpf.map_update", {i64(1), bytes("abcd"), i64(1)});
    denied("neura.net.ebpf.close", {i64(1)});
    denied("neura.net.ebpf.map_close", {i64(1)});
    denied("neura.net.unix.seqpacket.listen", {text("x")});
    denied("neura.net.unix.seqpacket.connect", {text("x")});
    denied("neura.net.unix.seqpacket.receive", {i64(1), i32(8), i64(0)});
    denied("neura.net.read", {i64(1), i32(4), i64(0)});
    denied("neura.net.write", {i64(1), bytes("x")});
    denied("neura.net.close", {i64(1)});
    denied("neura.net.handoff.detach", {i32(0), i64(1), i64(1)});
    denied("neura.net.handoff.pending", {i32(0), i64(1)});
    denied("neura.net.handoff.adopt", {i32(0), i64(1)});
    denied("neura.ffi.abi", {});
    denied("neura.ffi.arena.open", {});
    denied("neura.ffi.arena.close", {i64(1)});
    denied("neura.ffi.alloc", {i64(0), i64(8), i64(8)});
    denied("neura.ffi.library.open", {i64(0), text(c_library)});
    denied("neura.ffi.library.default", {});
    denied("neura.ffi.library.embedded", {});
    denied("neura.ffi.symbol", {i64(0), text("abs")});
    denied("neura.ffi.read", {i64(1), i64(1)});
    denied("neura.ffi.write", {i64(1), bytes("x")});
    denied("neura.ffi.strlen", {i64(1), i64(1)});
    denied("neura.ffi.call", {i64(1), bytes(""), bytes("")});
    denied("neura.ffi.upcall.create", {i64(0), i64(0), bytes("")});
    // A browser page serves the ui and history groups; a native run answers them with error 14.
    denied("neura.ui.root.open", {text("#app")});
    denied("neura.ui.root.close", {i64(1)});
    denied("neura.ui.template", {i64(1), text("{}")});
    denied("neura.ui.commit", {i64(1), bytes("\x01")});
    denied("neura.ui.event.next", {i64(1), i32(16)});
    denied("neura.ui.stats", {i64(1)});
    denied("neura.ui.focus", {i64(1), text("name")});
    denied("neura.history.current", {});
    denied("neura.history.push", {text("/")});
    denied("neura.history.replace", {text("/")});
    denied("neura.history.next", {});
    denied("neura.history.link", {text("/")});
    // Denial comes first, whatever the arguments.
    denied("neura.entropy.fill", {i32(-1)});
    // Console output and process exit need no capability.
    expect_ok(host.call("neura.console.write", {i32(1), bytes("x")}), "console");
    check(host.call("neura.process.exit", {i32(0)}).exit_status == 0, "process exit");
}

NEURA_TEST(host, native_services_allocate_read_write_and_call) {
    nvm::Capabilities capabilities;
    capabilities.native = true;
    Host host(capabilities);
    const auto abi = host.call("neura.ffi.abi", {});
    expect_ok(abi, "abi");
    check(abi.value.elements.size() == 2 && abi.value.elements[1].bytes.size() == 24, "abi layout bytes");
    check(abi.value.elements[0].bytes == nvm::native_target_triple(), "abi triple");

    const auto arena = host.call("neura.ffi.arena.open", {});
    expect_ok(arena, "arena");
    const auto block = host.call("neura.ffi.alloc", {arena.value, i64(16), i64(8)});
    expect_ok(block, "alloc");
    check(as_i64(block.value) % 8 == 0, "aligned allocation");
    expect_error(host.call("neura.ffi.alloc", {arena.value, i64(8), i64(3)}), host_error::invalid_input,
                 "alignment not a power of two");
    expect_error(host.call("neura.ffi.alloc", {i64(99), i64(8), i64(8)}), host_error::invalid_input,
                 "unknown arena");
    const auto zeroed = host.call("neura.ffi.read", {block.value, i64(4)});
    check(zeroed.success && zeroed.value.bytes == std::string(4, '\0'), "allocations are zeroed");
    expect_ok(host.call("neura.ffi.write", {block.value, bytes(std::string("hi\0", 3))}), "write");
    const auto length = host.call("neura.ffi.strlen", {block.value, i64(16)});
    check(length.success && as_i64(length.value) == 2, "strlen stops at the NUL");

    const auto lookup = host.call("neura.ffi.library.default", {});
    expect_ok(lookup, "default lookup");
    const auto abs = host.call("neura.ffi.symbol", {lookup.value, text("abs")});
    expect_ok(abs, "abs symbol");
    expect_error(host.call("neura.ffi.symbol", {lookup.value, text("no_such_symbol_neura")}), host_error::not_found,
                 "missing symbol");
    expect_error(host.call("neura.ffi.library.open", {i64(0), text("/no/such/library.so")}), host_error::not_found,
                 "missing library");
    expect_error(host.call("neura.ffi.library.embedded", {}), host_error::not_found, "no embedded library");

    // int abs(int): version 1, not variadic (0xffff), one argument, int32 result, int32 argument.
    const std::string signature{'\x01', '\xff', '\xff', '\x01', '\x00', '\x06', '\x06'};
    const std::int32_t argument = -42;
    std::string packed(4, '\0');
    std::memcpy(packed.data(), &argument, 4);
    const auto called = host.call("neura.ffi.call", {abs.value, bytes(signature), bytes(packed)});
    expect_ok(called, "abs call");
    std::int32_t answer = 0;
    std::memcpy(&answer, called.value.bytes.data(), 4);
    check(answer == 42, "abs(-42) is 42");
    expect_error(host.call("neura.ffi.call", {abs.value, bytes(signature), bytes("x")}), host_error::invalid_input,
                 "short arguments");
    expect_error(host.call("neura.ffi.call", {abs.value, bytes(std::string{'\x02'}), bytes("")}),
                 host_error::invalid_input, "unknown signature version");
    // A float in a variadic position is rejected: fixed count 1, two arguments.
    const std::string variadic{'\x01', '\x01', '\x00', '\x02', '\x00', '\x06', '\x0c', '\x0a'};
    expect_error(host.call("neura.ffi.call", {abs.value, bytes(variadic), bytes(std::string(12, '\0'))}),
                 host_error::invalid_input, "unpromoted variadic float");

    const auto math = host.call("neura.ffi.library.open", {arena.value, text(math_library)});
    expect_ok(math, "libm through the arena");
    expect_ok(host.call("neura.ffi.symbol", {math.value, text("cos")}), "cos in libm");

    expect_ok(host.call("neura.ffi.arena.close", {arena.value}), "arena close");
    expect_error(host.call("neura.ffi.arena.close", {arena.value}), host_error::invalid_input, "second close");
    expect_error(host.call("neura.ffi.symbol", {math.value, text("cos")}), host_error::invalid_input,
                 "a library unloaded with its arena");
    host.services.end_run();
}

NEURA_TEST(host, process_exit_is_terminal) {
    Host host({});
    const auto exit = host.call("neura.process.exit", {i32(255)});
    check(exit.success && exit.exit_status == 255, "terminal completion with the status");
    expect_error(host.call("neura.process.exit", {i32(256)}), host_error::invalid_input, "status 256");
    expect_error(host.call("neura.process.exit", {i32(-1)}), host_error::invalid_input, "status -1");
}

NEURA_TEST(host, clock_entropy_and_environment_services) {
    Host host(everything());
    const auto before = std::chrono::system_clock::now();
    const auto wall = host.call("neura.clock.wall", {});
    expect_ok(wall, "wall");
    check_equal(wall.value.elements.size(), std::size_t{2}, "seconds and nanoseconds");
    const auto seconds = as_i64(wall.value.elements[0]);
    const auto nanos = as_i32(wall.value.elements[1]);
    const auto expected = std::chrono::duration_cast<std::chrono::seconds>(before.time_since_epoch()).count();
    check(seconds >= expected && seconds <= expected + 5, "wall seconds follow the system clock");
    check(nanos >= 0 && nanos < 1'000'000'000, "nanoseconds in range");
    const auto first = as_i64(host.call("neura.clock.monotonic", {}).value);
    expect_ok(host.call("neura.clock.sleep", {i64(2'000'000)}), "sleep");
    const auto second = as_i64(host.call("neura.clock.monotonic", {}).value);
    check(second - first >= 2'000'000, "monotonic time covers the sleep");
    expect_ok(host.call("neura.clock.sleep", {i64(0)}), "sleep 0");
    expect_error(host.call("neura.clock.sleep", {i64(-1)}), host_error::invalid_input, "negative sleep");

    const auto random = host.call("neura.entropy.fill", {i32(32)});
    expect_ok(random, "entropy");
    check_equal(random.value.bytes.size(), std::size_t{32}, "requested count");
    check(random.value.bytes != host.call("neura.entropy.fill", {i32(32)}).value.bytes, "fresh bytes");
    check(host.call("neura.entropy.fill", {i32(0)}).value.bytes.empty(), "zero bytes");
    expect_error(host.call("neura.entropy.fill", {i32(-1)}), host_error::invalid_input, "negative count");
    expect_error(host.call("neura.entropy.fill", {i32(nvm::max_entropy_bytes + 1)}), host_error::invalid_input,
                 "too many bytes");

    ::setenv("NEURA_HOST_TEST_VALUE", "grüße", 1);
    const auto found = host.call("neura.env.get", {text("NEURA_HOST_TEST_VALUE")});
    expect_ok(found, "env found");
    check(found.value.elements.at(0).bits == 1 && found.value.elements.at(1).bytes == "grüße", "value");
    ::unsetenv("NEURA_HOST_TEST_VALUE");
    const auto missing = host.call("neura.env.get", {text("NEURA_HOST_TEST_VALUE")});
    check(missing.success && missing.value.elements.at(0).bits == 0, "missing");
    ::setenv("NEURA_HOST_TEST_VALUE", "\xff", 1);
    expect_error(host.call("neura.env.get", {text("NEURA_HOST_TEST_VALUE")}), host_error::unsupported,
                 "a value that is not UTF-8");
    ::unsetenv("NEURA_HOST_TEST_VALUE");
    expect_error(host.call("neura.env.get", {text("")}), host_error::invalid_input, "empty name");
    expect_error(host.call("neura.env.get", {text("A=B")}), host_error::invalid_input, "name with =");
    expect_error(host.call("neura.env.get", {text(std::string("A\0B", 3))}), host_error::invalid_input, "NUL");
}

NEURA_TEST(host, file_services_report_error_codes) {
    TemporaryDirectory dir("files");
    Host host(everything());
    const auto open = [&](const std::string& path, std::int32_t mode) {
        return host.call("neura.fs.open", {text(path), i32(mode)});
    };
    expect_error(open(dir / "missing", 0), host_error::not_found, "read a missing file");
    auto created = open(dir / "a.txt", 4);
    expect_ok(created, "create new");
    const auto id = as_i64(created.value);
    check_equal(id, std::int64_t{1}, "IDs start at 1");
    expect_error(open(dir / "a.txt", 4), host_error::already_exists, "create existing");
    expect_error(open(dir.path().string(), 0), host_error::is_a_directory, "open a directory");
    expect_error(open(dir / "a.txt/x", 1), host_error::not_a_directory, "file as directory");
    expect_error(open(dir / "a.txt", 5), host_error::invalid_input, "mode 5");
    expect_error(open("", 0), host_error::invalid_input, "empty path");
    expect_error(open(std::string("a\0b", 3), 0), host_error::invalid_input, "NUL in path");

    check_equal(as_i32(host.call("neura.fs.write", {i64(id), bytes("hello")}).value), 5, "write count");
    check_equal(as_i64(host.call("neura.fs.seek", {i64(id), i64(1), i32(0)}).value), std::int64_t{1}, "seek");
    check_equal(host.call("neura.fs.read", {i64(id), i32(3)}).value.bytes, std::string("ell"), "read");
    expect_error(host.call("neura.fs.read", {i64(id), i32(0)}), host_error::invalid_input, "read max 0");
    expect_error(host.call("neura.fs.seek", {i64(id), i64(0), i32(3)}), host_error::invalid_input, "origin 3");
    expect_error(host.call("neura.fs.seek", {i64(id), i64(-9), i32(0)}), host_error::invalid_input, "before start");
    expect_error(host.call("neura.fs.read", {i64(99), i32(3)}), host_error::invalid_input, "unknown ID");
    expect_ok(host.call("neura.fs.close", {i64(id)}), "close");
    expect_error(host.call("neura.fs.close", {i64(id)}), host_error::invalid_input, "closed ID");
    expect_error(host.call("neura.fs.write", {i64(id), bytes("x")}), host_error::invalid_input, "write closed");

    const auto reading = as_i64(open(dir / "a.txt", 0).value);
    check_equal(reading, std::int64_t{2}, "IDs are not reused");
    expect_error(host.call("neura.fs.write", {i64(reading), bytes("x")}), host_error::permission_denied,
                 "write a file opened for reading");
    const auto appending = as_i64(open(dir / "a.txt", 2).value);
    expect_error(host.call("neura.fs.read", {i64(appending), i32(1)}), host_error::permission_denied,
                 "read a file opened for appending");

    const auto stat = host.call("neura.fs.stat", {text(dir / "a.txt"), boolean(true)});
    expect_ok(stat, "stat");
    check(as_i32(stat.value.elements.at(0)) == 0 && as_i64(stat.value.elements.at(1)) == 5, "kind and size");
    check(as_i64(stat.value.elements.at(2)) > 1'600'000'000, "modified seconds");
    check_equal(as_i32(host.call("neura.fs.stat", {text(dir.path().string()), boolean(true)}).value.elements.at(0)), 1,
                "directory kind");
    expect_error(host.call("neura.fs.stat", {text(dir / "none"), boolean(true)}), host_error::not_found, "stat");

    expect_ok(host.call("neura.fs.make_directory", {text(dir / "sub")}), "make directory");
    expect_error(host.call("neura.fs.make_directory", {text(dir / "sub")}), host_error::already_exists, "exists");
    expect_error(host.call("neura.fs.make_directory", {text(dir / "x/y")}), host_error::not_found, "parent");
    write_text_file(dir.path() / "sub" / "z", "");
    write_text_file(dir.path() / "sub" / "B", "");
    write_text_file(dir.path() / "sub" / "\xc3\xa9", "");
    write_text_file(dir.path() / "sub" / "a", "");
    const auto listed = host.call("neura.fs.list", {text(dir / "sub")});
    expect_ok(listed, "list");
    std::vector<std::string> names;
    for (const auto& name : listed.value.elements) names.push_back(name.bytes);
    check(names == std::vector<std::string>{"B", "a", "z", "\xc3\xa9"}, "names sorted by bytes");
    expect_error(host.call("neura.fs.list", {text(dir / "a.txt")}), host_error::not_a_directory, "list a file");
    // Some file systems refuse to create a name that is not UTF-8: APFS
    // fails with EILSEQ. Such a directory can never list one, so the check
    // applies only where the name can exist.
    write_text_file(dir.path() / "sub" / "\xff", "");
    std::error_code not_created;
    if (fs::symlink_status(dir.path() / "sub" / "\xff", not_created).type() != fs::file_type::not_found) {
        expect_error(host.call("neura.fs.list", {text(dir / "sub")}), host_error::unsupported, "a name not UTF-8");
        fs::remove(dir.path() / "sub" / "\xff");
    } else {
        std::cout << "  this file system rejects names that are not UTF-8: that listing error was not checked\n";
    }

    expect_error(host.call("neura.fs.remove", {text(dir / "sub"), boolean(true)}), host_error::directory_not_empty,
                 "remove a full directory");
    expect_error(host.call("neura.fs.remove", {text(dir / "sub"), boolean(false)}), host_error::is_a_directory,
                 "remove a directory as a file");
    expect_error(host.call("neura.fs.remove", {text(dir / "a.txt"), boolean(true)}), host_error::not_a_directory,
                 "remove a file as a directory");
    expect_error(host.call("neura.fs.remove", {text(dir / "none"), boolean(false)}), host_error::not_found, "none");
    expect_ok(host.call("neura.fs.rename", {text(dir / "a.txt"), text(dir / "b.txt")}), "rename");
    expect_error(host.call("neura.fs.rename", {text(dir / "a.txt"), text(dir / "c.txt")}), host_error::not_found,
                 "rename a missing file");
    expect_error(host.call("neura.fs.rename", {text(dir / "b.txt"), text(dir / "sub")}), host_error::is_a_directory,
                 "rename a file over a directory");
    expect_ok(host.call("neura.fs.make_directory", {text(dir / "empty")}), "make directory");
    expect_error(host.call("neura.fs.rename", {text(dir / "empty"), text(dir / "sub")}),
                 host_error::directory_not_empty, "rename over a full directory");
    if (::geteuid() != 0) {
        write_text_file(dir.path() / "locked", "x");
        ::chmod((dir / "locked").c_str(), 0);
        expect_error(open(dir / "locked", 0), host_error::permission_denied, "unreadable file");
    }
}

NEURA_TEST(host, resolve_path_normalizes_and_follows_links) {
    TemporaryDirectory dir("resolve");
    fs::create_directories(dir.path() / "real" / "inner");
    fs::create_directory_symlink(dir.path() / "real", dir.path() / "link");
    fs::create_symlink("real/inner", dir.path() / "relative");
    fs::create_symlink("loop", dir.path() / "loop");
    const auto resolved = [](const std::string& path, bool follow = true) {
        const auto result = nvm::resolve_path(path, follow);
        if (result.error != 0) fail("cannot resolve " + path);
        return result.text();
    };
    const auto base = dir.path().string();
    check_equal(resolved(base + "//real/./inner/"), base + "/real/inner", "separators and dots");
    check_equal(resolved(base + "/real/../real/inner/.."), base + "/real", "parent components");
    check_equal(resolved(base + "/link/inner"), base + "/real/inner", "absolute link");
    check_equal(resolved(base + "/relative"), base + "/real/inner", "relative link");
    check_equal(resolved(base + "/relative", false), base + "/relative", "last link kept");
    check_equal(resolved(base + "/link/../x"), base + "/x", "parent of a link's target");
    check_equal(resolved(base + "/missing/../x/y"), base + "/x/y", "lexical after a missing component");
    check_equal(resolved("/.."), std::string("/"), "parent of the root");
    check_equal(resolved("."), fs::current_path().string(), "relative to the current directory");
    check_equal(nvm::resolve_path(base + "/loop/x", true).error, host_error::other, "link loop");
    check_equal(nvm::resolve_path("", true).error, host_error::invalid_input, "empty path");
}

NEURA_TEST(host, file_prefixes_reject_escapes) {
    TemporaryDirectory dir("prefix");
    const auto allowed = dir.path() / "allowed";
    const auto outside = dir.path() / "outside";
    fs::create_directories(allowed / "sub");
    fs::create_directories(outside);
    write_text_file(outside / "secret", "s");
    fs::create_directory_symlink(outside, allowed / "escape");
    fs::create_symlink(outside / "planted", allowed / "dangling");
    fs::create_directory_symlink(allowed / "sub", allowed / "inside");
    nvm::Capabilities capabilities;
    capabilities.fs = true;
    capabilities.fs_prefixes = {allowed.string()};
    Host host(capabilities);
    const auto path = [&](std::string_view child) { return text((allowed / child).string()); };
    const auto denied = [&](std::string_view name, std::vector<HostValue> arguments) {
        expect_error(host.call(name, std::move(arguments)), host_error::capability_denied, name);
    };
    expect_ok(host.call("neura.fs.open", {path("sub/f"), i32(1)}), "inside the prefix");
    expect_ok(host.call("neura.fs.list", {text(allowed.string())}), "the prefix itself");
    expect_ok(host.call("neura.fs.open", {path("inside/g"), i32(1)}), "a link that stays inside");
    denied("neura.fs.open", {path("../outside/secret"), i32(0)});
    denied("neura.fs.open", {path("sub/../../outside/secret"), i32(0)});
    denied("neura.fs.open", {path("escape/secret"), i32(0)});
    denied("neura.fs.list", {path("escape")});
    denied("neura.fs.stat", {path("escape"), boolean(true)});
    denied("neura.fs.open", {text((dir.path() / "allowed-sibling").string()), i32(1)});
    denied("neura.fs.rename", {path("sub/f"), path("escape/f")});
    // Opening a dangling link would create its target outside the prefix.
    denied("neura.fs.open", {path("dangling"), i32(1)});
    check(!fs::exists(outside / "planted"), "nothing created through the link");
    // CreateNew does not follow the last component; the link exists.
    expect_error(host.call("neura.fs.open", {path("dangling"), i32(4)}), host_error::already_exists, "create new");
    check(!fs::exists(outside / "planted"), "still nothing created");
    // Operations on the link entry itself stay inside the prefix.
    const auto link = host.call("neura.fs.stat", {path("escape"), boolean(false)});
    expect_ok(link, "stat of the link itself");
    check_equal(as_i32(link.value.elements.at(0)), 2, "a link is kind Other");
    expect_ok(host.call("neura.fs.remove", {path("escape"), boolean(false)}), "remove the link");
    check(fs::exists(outside / "secret"), "the target survives");
    // A relative prefix resolves against the current directory.
    const auto previous = fs::current_path();
    fs::current_path(dir.path());
    {
        nvm::Capabilities relative;
        relative.fs = true;
        relative.fs_prefixes = {"allowed"};
        Host inner(relative);
        expect_ok(inner.call("neura.fs.stat", {text("allowed/sub"), boolean(true)}), "relative inside");
        expect_error(inner.call("neura.fs.stat", {text("outside"), boolean(true)}), host_error::capability_denied,
                     "relative outside");
        expect_error(inner.call("neura.fs.stat", {text((dir.path() / "outside").string()), boolean(true)}),
                     host_error::capability_denied, "absolute outside");
    }
    fs::current_path(previous);
}

#ifndef _WIN32
namespace {

// Runs `change` once, the first time the file services pass a path that ends
// in `suffix` to the test seam, between their check and their use.
class SwapAfterCheck {
public:
    SwapAfterCheck(std::string suffix, std::function<void()> change) {
        nvm::fs_checked_hook = [suffix = std::move(suffix), change = std::move(change),
                                done = false](const std::string& path) mutable {
            if (done || !path.ends_with(suffix)) return;
            done = true;
            change();
        };
    }
    ~SwapAfterCheck() { nvm::fs_checked_hook = nullptr; }
    SwapAfterCheck(const SwapAfterCheck&) = delete;
    SwapAfterCheck& operator=(const SwapAfterCheck&) = delete;
};

// A prefix `allowed` holding the directory d with a file, a file f, and a
// directory `outside` beside it with a secret; `swap_d` and `swap_f` replace
// d and f by links to `outside` and its secret.
struct RaceTree {
    explicit RaceTree(std::string_view name) : dir(name) {
        fs::create_directories(allowed() / "d");
        fs::create_directories(outside());
        write_text_file(allowed() / "d" / "secret", "inside");
        write_text_file(allowed() / "f", "inside");
        write_text_file(outside() / "secret", "OUTSIDE");
    }
    fs::path allowed() const { return dir.path() / "allowed"; }
    fs::path outside() const { return dir.path() / "outside"; }
    HostValue path(std::string_view child) const { return text((allowed() / child).string()); }
    void swap_d() const {
        fs::rename(allowed() / "d", allowed() / "moved");
        fs::create_directory_symlink(outside(), allowed() / "d");
    }
    void swap_f() const {
        fs::remove(allowed() / "f");
        fs::create_symlink(outside() / "secret", allowed() / "f");
    }
    nvm::Capabilities capabilities() const {
        nvm::Capabilities granted;
        granted.fs = true;
        granted.fs_prefixes = {allowed().string()};
        return granted;
    }

    TemporaryDirectory dir;
};

} // namespace

// A path is resolved and checked once and then used through descriptors: a
// directory on the way, or the last component, replaced by a link after the
// check is refused, for every file service, instead of being followed out
// of the prefix.
NEURA_TEST(host, file_prefixes_refuse_a_link_swapped_in_after_the_check) {
    const auto refused = [](std::string_view what, std::string service, std::vector<HostValue> arguments,
                            bool swap_last, std::string suffix) {
        RaceTree tree("swap");
        Host host(tree.capabilities());
        {
            SwapAfterCheck swap(std::move(suffix), [&] { swap_last ? tree.swap_f() : tree.swap_d(); });
            for (auto& argument : arguments) {
                if (argument.bytes.starts_with("@")) argument = tree.path(argument.bytes.substr(1));
            }
            expect_error(host.call(service, arguments), host_error::capability_denied, std::string(what));
        }
        check_equal(read_text_file(tree.outside() / "secret"), std::string("OUTSIDE"),
                    std::string(what) + ": the secret outside is untouched");
        check(!fs::exists(tree.outside() / "new") && !fs::exists(tree.outside() / "renamed"),
              std::string(what) + ": nothing was created outside");
    };
    const auto at = [](std::string child) { return text("@" + child); };
    for (const auto mode : {0, 1, 2, 3}) {
        refused("open mode " + std::to_string(mode) + " through a swapped directory", "neura.fs.open",
                {at("d/secret"), i32(mode)}, false, "/d/secret");
        refused("open mode " + std::to_string(mode) + " of a swapped last component", "neura.fs.open",
                {at("f"), i32(mode)}, true, "/f");
    }
    refused("create through a swapped directory", "neura.fs.open", {at("d/new"), i32(4)}, false, "/d/new");
    refused("stat through a swapped directory", "neura.fs.stat", {at("d/secret"), boolean(true)}, false, "/d/secret");
    refused("stat of a swapped last component", "neura.fs.stat", {at("f"), boolean(true)}, true, "/f");
    refused("list of a swapped directory", "neura.fs.list", {at("d")}, false, "/d");
    refused("make a directory through a swapped directory", "neura.fs.make_directory", {at("d/new")}, false,
            "/d/new");
    refused("remove through a swapped directory", "neura.fs.remove", {at("d/secret"), boolean(false)}, false,
            "/d/secret");
    refused("rename through a swapped directory", "neura.fs.rename", {at("d/secret"), at("renamed")}, false,
            "/d/secret");
    refused("remove a tree through a swapped directory", "neura.fs.remove_tree", {at("d/secret")}, false,
            "/d/secret");
    // The rules of the static case hold: a link that stays inside is
    // followed, one that leads out is refused.
    RaceTree tree("static");
    fs::create_directory_symlink(tree.allowed() / "d", tree.allowed() / "inner");
    Host host(tree.capabilities());
    const auto opened = host.call("neura.fs.open", {tree.path("inner/secret"), i32(0)});
    expect_ok(opened, "a link inside the prefix is followed");
    tree.swap_d();
    expect_error(host.call("neura.fs.open", {tree.path("d/secret"), i32(0)}), host_error::capability_denied,
                 "a link out of the prefix is refused");
}

#ifdef NEURA_NVM_TLS
// Credential files for TLS are opened through the same check.
NEURA_TEST(host, tls_credential_files_refuse_a_link_swapped_in_after_the_check) {
    for (const bool swap_last : {false, true}) {
        RaceTree tree("tls-swap");
        const auto granted = tree.capabilities();
        const std::vector<nvm::ResolvedPath> prefixes{nvm::resolve_path(tree.allowed().string(), true)};
        std::string path = (tree.allowed() / (swap_last ? "f" : "d/secret")).string();
        {
            SwapAfterCheck swap(swap_last ? "/f" : "/d/secret", [&] { swap_last ? tree.swap_f() : tree.swap_d(); });
            check_equal(nvm::provider::tls_material::read(granted, prefixes, path), host_error::capability_denied,
                        swap_last ? "a swapped credential file" : "a credential file below a swapped directory");
        }
        check(path != "OUTSIDE", "the secret was not read");
    }
    RaceTree tree("tls-static");
    const std::vector<nvm::ResolvedPath> prefixes{nvm::resolve_path(tree.allowed().string(), true)};
    std::string inside = (tree.allowed() / "f").string();
    check_equal(nvm::provider::tls_material::read(tree.capabilities(), prefixes, inside), std::uint32_t{0},
                "a credential file inside is read");
    check_equal(inside, std::string("inside"), "its bytes");
}
#endif

// Std.Fs.Fs.remove_tree never descends into a link, also when a directory it
// is about to enter is replaced by one, with or without prefixes.
NEURA_TEST(host, remove_tree_does_not_follow_a_directory_swapped_for_a_link) {
    for (const bool prefixed : {false, true}) {
        RaceTree tree(prefixed ? "tree-prefixed" : "tree-open");
        fs::create_directories(tree.allowed() / "d" / "deeper");
        write_text_file(tree.allowed() / "d" / "deeper" / "x", "x");
        Host host(prefixed ? tree.capabilities() : everything());
        {
            SwapAfterCheck swap("/d", [&] { tree.swap_d(); });
            (void)host.call("neura.fs.remove_tree", {text(tree.allowed().string())});
        }
        check_equal(read_text_file(tree.outside() / "secret"), std::string("OUTSIDE"),
                    std::string(prefixed ? "prefixed" : "open") + ": the directory a link leads to is untouched");
        check(!fs::is_symlink(tree.allowed() / "d"), "the link itself was removed");
    }
    // Without a race the whole tree goes, links as entries.
    RaceTree tree("tree-plain");
    fs::create_directory_symlink(tree.outside(), tree.allowed() / "link");
    Host host(tree.capabilities());
    expect_ok(host.call("neura.fs.remove_tree", {text(tree.allowed().string())}), "remove the tree");
    check(!fs::exists(tree.allowed()), "the tree is gone");
    check_equal(read_text_file(tree.outside() / "secret"), std::string("OUTSIDE"), "the link's target survives");
    expect_error(host.call("neura.fs.remove_tree", {text(tree.allowed().string())}), host_error::not_found,
                 "a missing tree");
    expect_error(host.call("neura.fs.remove_tree", {text(tree.outside().string())}), host_error::capability_denied,
                 "a tree outside the prefix");
}
#endif

NEURA_TEST(host, file_ids_are_limited_and_released_when_a_run_ends) {
    TemporaryDirectory dir("limit");
    write_text_file(dir.path() / "f", "x");
    const auto baseline = open_descriptors();
    Host host(everything());
    for (std::size_t i = 0; i < nvm::max_open_ids; ++i) {
        expect_ok(host.call("neura.fs.open", {text(dir / "f"), i32(0)}), "open within the limit");
    }
    expect_error(host.call("neura.fs.open", {text(dir / "f"), i32(0)}), host_error::other, "one too many");
    check_equal(host.services.open_files(), nvm::max_open_ids, "open count");
    check_equal(open_descriptors(), baseline + nvm::max_open_ids, "descriptors held");
    expect_ok(host.call("neura.fs.close", {i64(10)}), "close one");
    expect_ok(host.call("neura.fs.open", {text(dir / "f"), i32(0)}), "room again");
    host.services.end_run();
    check_equal(host.services.open_files(), std::size_t{0}, "nothing open after the run");
    check_equal(open_descriptors(), baseline, "descriptors released");
    check_equal(as_i64(host.call("neura.fs.open", {text(dir / "f"), i32(0)}).value), std::int64_t{1},
                "IDs restart in the next run");
    // Also after a run that closed its files itself: the next run may be
    // another client's, and must not learn how many this one opened.
    host.services.end_run();
    for (std::int64_t id = 1; id <= 3; ++id) {
        expect_ok(host.call("neura.fs.open", {text(dir / "f"), i32(0)}), "open and close");
        expect_ok(host.call("neura.fs.close", {i64(id)}), "close by the run");
    }
    host.services.end_run();
    check_equal(as_i64(host.call("neura.fs.open", {text(dir / "f"), i32(0)}).value), std::int64_t{1},
                "IDs start again after a run that left nothing open");
    host.services.end_run();
}

// Connects a client to a fresh listener and accepts it; returns the
// listener, client, and server IDs.
std::array<std::int64_t, 3> connected(Host& host) {
    const auto listener = host.call("neura.net.listen", {text("127.0.0.1"), i32(0)});
    expect_ok(listener, "listen");
    const auto port = host.call("neura.net.local_port", {listener.value});
    expect_ok(port, "local port");
    check(as_i32(port.value) > 0, "a chosen port");
    const auto client = host.call("neura.net.connect", {text("127.0.0.1"), port.value, i64(5'000'000'000)});
    expect_ok(client, "connect");
    const auto server = host.call("neura.net.accept", {listener.value});
    expect_ok(server, "accept");
    return {as_i64(listener.value), as_i64(client.value), as_i64(server.value)};
}

NEURA_TEST(host, socket_services_report_error_codes) {
    Host host(everything());
    const auto [listener, client, server] = connected(host);
    check_equal(as_i32(host.call("neura.net.write", {i64(client), bytes("ping")}).value), 4, "write count");
    check_equal(host.call("neura.net.read", {i64(server), i32(64), i64(0)}).value.bytes, std::string("ping"), "read");
    expect_error(host.call("neura.net.read", {i64(server), i32(8), i64(20'000'000)}), host_error::timed_out,
                 "read timeout");
    expect_error(host.call("neura.net.read", {i64(server), i32(0), i64(0)}), host_error::invalid_input, "max 0");
    expect_error(host.call("neura.net.read", {i64(server), i32(8), i64(-1)}), host_error::invalid_input,
                 "negative timeout");
    expect_error(host.call("neura.net.read", {i64(listener), i32(8), i64(0)}), host_error::invalid_input,
                 "read a listener");
    expect_error(host.call("neura.net.accept", {i64(client)}), host_error::invalid_input, "accept on a stream");
    expect_error(host.call("neura.net.write", {i64(77), bytes("x")}), host_error::invalid_input, "unknown ID");
    expect_error(host.call("neura.net.connect", {text("127.0.0.1"), i32(70000), i64(0)}), host_error::invalid_input,
                 "port out of range");
    expect_error(host.call("neura.net.connect", {text(""), i32(80), i64(0)}), host_error::invalid_input, "no host");
    // The strict dotted-decimal rule applies even on platforms where
    // inet_pton accepts leading zeroes, including in an IPv6 suffix. Such a
    // shorthand is a host name, which no name service answers, so it never
    // reaches the listener on 127.0.0.1.
    const auto listening_port = host.call("neura.net.local_port", {i64(listener)});
    for (const char* shorthand : {"127.1", "2130706433", "0x7f.0.0.1", "0177.0.0.1", "127.0.1",
                                  "127.00.0.1", "127.0.00.1", "127.0.08.1", "127.0.0.01", "::ffff:127.0.0.01"}) {
        expect_error(host.call("neura.net.connect", {text(shorthand), listening_port.value, i64(2'000'000'000)}),
                     host_error::not_found, shorthand);
        expect_error(host.call("neura.net.resolve", {text(shorthand), i32(0)}), host_error::not_found, shorthand);
        expect_error(host.call("neura.net.listen", {text(shorthand), i32(0)}), host_error::not_found, shorthand);
    }
    check(neura::nvm::provider::numeric_shorthand("127.1"), "shorthand");
    check(neura::nvm::provider::numeric_shorthand("::ffff:127.00.0.1%2"), "padded IPv4 suffix with a zone");
    check(!neura::nvm::provider::numeric_shorthand("01.example.com"), "numeric label in a host name");
    check(!neura::nvm::provider::numeric_shorthand("127.0.0.1"), "dotted quad");
    check(!neura::nvm::provider::numeric_shorthand("::ffff:127.0.0.1"), "mapped");
    check(!neura::nvm::provider::numeric_shorthand("fe80::1%lo"), "zoned");
    check(!neura::nvm::provider::numeric_shorthand("010.example.net"), "numeric label in a name");
    check(!neura::nvm::provider::numeric_shorthand("localhost"), "a name");
    // A part with a leading zero is no address on any host, whatever the C
    // library's inet_pton makes of it, and is a shorthand where the library's
    // resolver would read it as a number.
    {
        using neura::nvm::provider::strict_inet_pton;
        unsigned char raw[16];
        for (const char* address : {"177.0.0.1", "0.0.0.0", "10.0.200.1", "255.255.255.255"}) {
            check(strict_inet_pton(AF_INET, address, raw) == 1, address);
        }
        for (const char* refused : {"0177.0.0.1", "1.02.3.4", "1.2.3.00", "08.1.1.1", "127.1", ""}) {
            check(strict_inet_pton(AF_INET, refused, raw) == 0, std::string("refused: ") + refused);
        }
        for (const char* address : {"::1", "fe80::1", "::ffff:127.0.0.1", "2001:db8::10.0.0.1", "::"}) {
            check(strict_inet_pton(AF_INET6, address, raw) == 1, address);
        }
        for (const char* refused : {"::ffff:0177.0.0.1", "::ffff:1.2.3.04", "1.2.3.4"}) {
            check(strict_inet_pton(AF_INET6, refused, raw) == 0, std::string("refused: ") + refused);
        }
        check(neura::nvm::provider::numeric_shorthand("0177.0.0.1"), "a leading zero");
    }
    // A timeout near INT64_MAX is no practical limit: the deadline stops at
    // the clock's last point instead of wrapping into the past.
    {
        using Clock = std::chrono::steady_clock;
        const auto now = Clock::now();
        check(neura::nvm::provider::steady_deadline(now, INT64_MAX) == Clock::time_point::max(), "far deadline");
        check(neura::nvm::provider::steady_deadline(now, 0) == now, "zero deadline");
        check(neura::nvm::provider::steady_deadline(now, 5) == now + std::chrono::nanoseconds(5), "near deadline");
        for (int round = 0; round < 20; ++round) {
            const auto far = host.call("neura.net.connect", {text("127.0.0.1"), listening_port.value, i64(INT64_MAX)});
            expect_ok(far, "connect with the largest timeout");
            expect_ok(host.call("neura.net.close", {far.value}), "close the far connection");
        }
    }
    expect_error(host.call("neura.net.listen", {text("127.0.0.1"), i32(-1)}), host_error::invalid_input, "port -1");

    // The peer closed: the stream ends, and writes soon fail with a reset.
    // The first write after the close is accepted locally and draws the
    // peer's reset, which a later write reports. Linux handles the reset of
    // a loopback connection within that first call; macOS handles it
    // asynchronously, and on a loaded machine many writes can be accepted
    // before it arrives. So the writes continue, a millisecond apart, until
    // one fails or a deadline passes.
    expect_ok(host.call("neura.net.close", {i64(server)}), "close the server side");
    check(host.call("neura.net.read", {i64(client), i32(8), i64(0)}).value.bytes.empty(), "end of stream");
    HostCompletion failed = HostCompletion::ok();
    const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (failed.success && std::chrono::steady_clock::now() < give_up) {
        failed = host.call("neura.net.write", {i64(client), bytes("after close")});
        if (failed.success) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    expect_error(failed, host_error::connection_reset, "write after the peer closed");

    const auto port = as_i32(host.call("neura.net.local_port", {i64(listener)}).value);
    expect_error(host.call("neura.net.listen", {text("127.0.0.1"), i32(port)}), host_error::already_exists,
                 "address in use");
    expect_ok(host.call("neura.net.close", {i64(listener)}), "close the listener");
    expect_error(host.call("neura.net.close", {i64(listener)}), host_error::invalid_input, "closed twice");
    expect_error(host.call("neura.net.connect", {text("127.0.0.1"), i32(port), i64(1'000'000'000)}),
                 host_error::connection_refused, "nothing listening");
}

NEURA_TEST(host, socket_ids_are_limited_and_released_when_a_run_ends) {
    const auto baseline = open_descriptors();
    Host host(everything());
    const auto [listener, client, server] = connected(host);
    const auto port = host.call("neura.net.local_port", {i64(listener)}).value;
    while (host.services.open_sockets() + 2 <= nvm::max_open_ids) {
        expect_ok(host.call("neura.net.connect", {text("127.0.0.1"), port, i64(0)}), "connect within the limit");
        expect_ok(host.call("neura.net.accept", {i64(listener)}), "accept within the limit");
    }
    expect_ok(host.call("neura.net.connect", {text("127.0.0.1"), port, i64(0)}), "the last ID");
    check_equal(host.services.open_sockets(), nvm::max_open_ids, "open count");
    expect_error(host.call("neura.net.accept", {i64(listener)}), host_error::other, "accept beyond the limit");
    expect_error(host.call("neura.net.connect", {text("127.0.0.1"), port, i64(0)}), host_error::other,
                 "connect beyond the limit");
    expect_error(host.call("neura.net.listen", {text("127.0.0.1"), i32(0)}), host_error::other,
                 "listen beyond the limit");
    host.services.end_run();
    check_equal(host.services.open_sockets(), std::size_t{0}, "nothing open after the run");
    check_equal(open_descriptors(), baseline, "descriptors released");
    (void)client;
    (void)server;
}

// The hand-off of accepted connections (src/nvm/handoff_provider.cpp): a
// connection is marked unadopted once, adopted once, counted per listener while
// unadopted and open, and closed by the end of the run like any other.
NEURA_TEST(host, handoff_adopts_once_and_the_run_end_closes_what_is_left) {
    const auto baseline = open_descriptors();
    Host host(everything());
    const auto [listener, client, server] = connected(host);
    const auto pending = [&] {
        return as_i32(host.call("neura.net.handoff.pending", {i32(0), i64(listener)}).value);
    };
    check_equal(pending(), 0, "nothing unadopted yet");
    expect_ok(host.call("neura.net.handoff.detach", {i32(0), i64(server), i64(listener)}), "detach");
    expect_error(host.call("neura.net.handoff.detach", {i32(0), i64(server), i64(listener)}),
                 host_error::invalid_input, "detach twice");
    expect_error(host.call("neura.net.handoff.detach", {i32(0), i64(listener), i64(listener)}),
                 host_error::invalid_input, "a listener is not a connection");
    expect_error(host.call("neura.net.handoff.detach", {i32(2), i64(client), i64(listener)}),
                 host_error::invalid_input, "unknown kind");
    expect_error(host.call("neura.net.handoff.detach", {i32(1), i64(server), i64(listener)}),
                 host_error::invalid_input, "kind 1 is not a kind");
    check_equal(pending(), 1, "one unadopted");
    expect_error(host.call("neura.net.handoff.adopt", {i32(1), i64(server)}), host_error::invalid_input,
                 "adopted as the wrong kind");
    expect_ok(host.call("neura.net.handoff.adopt", {i32(0), i64(server)}), "adopt");
    expect_error(host.call("neura.net.handoff.adopt", {i32(0), i64(server)}), host_error::busy, "adopt twice");
    check_equal(pending(), 0, "adopted");
    expect_ok(host.call("neura.net.close", {i64(server)}), "close the adopted stream");
    expect_error(host.call("neura.net.handoff.adopt", {i32(0), i64(server)}), host_error::invalid_input,
                 "adopt after close");

    // A connection closed while unadopted no longer counts, and its ID is not reused.
    const auto port = host.call("neura.net.local_port", {i64(listener)}).value;
    expect_ok(host.call("neura.net.connect", {text("127.0.0.1"), port, i64(0)}), "second client");
    const auto second = as_i64(host.call("neura.net.accept", {i64(listener)}).value);
    check(second > server, "IDs only grow");
    expect_ok(host.call("neura.net.handoff.detach", {i32(0), i64(second), i64(listener)}), "detach the second");
    expect_ok(host.call("neura.net.close", {i64(second)}), "close it unadopted");
    check_equal(pending(), 0, "a closed connection does not count");
    expect_error(host.call("neura.net.handoff.adopt", {i32(0), i64(second)}), host_error::invalid_input,
                 "adopt a connection closed while unadopted");

    // The end of the run closes an unadopted connection with the rest.
    expect_ok(host.call("neura.net.connect", {text("127.0.0.1"), port, i64(0)}), "third client");
    const auto third = as_i64(host.call("neura.net.accept", {i64(listener)}).value);
    expect_ok(host.call("neura.net.handoff.detach", {i32(0), i64(third), i64(listener)}), "detach the third");
    check_equal(pending(), 1, "the third is unadopted");
    host.services.end_run();
    check_equal(host.services.open_sockets(), std::size_t{0}, "nothing open after the run");
    check_equal(open_descriptors(), baseline, "descriptors released");
    expect_error(host.call("neura.net.handoff.adopt", {i32(0), i64(third)}), host_error::invalid_input,
                 "nothing to adopt after the run");
    (void)client;
}

NEURA_TEST(host, trace_files_round_trip) {
    nvm::Trace trace;
    nvm::TraceEntry write;
    write.import = "neura.console.write";
    write.version = 1;
    write.arguments = {i32(1), bytes(std::string("a\"b\\c\n\r\t\x01\xff\0z", 12))};
    write.completion = HostCompletion::ok(i32(3));
    nvm::TraceEntry stat;
    stat.import = "neura.fs.stat";
    stat.version = 1;
    stat.arguments = {text("/tmp"), boolean(true)};
    HostValue nested;
    nested.elements = {i32(1), i64(-5), HostValue{}, text("x")};
    HostValue list;
    list.elements = {nested, HostValue{}};
    stat.completion = HostCompletion::ok(list);
    nvm::TraceEntry failed;
    failed.import = "neura.fs.open";
    failed.version = 7;
    failed.arguments = {};
    failed.completion = HostCompletion::failed(i32(14));
    nvm::TraceEntry exit;
    exit.import = "neura.process.exit";
    exit.version = 1;
    exit.arguments = {i32(3)};
    exit.completion = HostCompletion::terminate(3);
    trace.entries = {write, stat, failed, exit};
    trace.outcome.completed = false;
    trace.outcome.trap = nvm::TrapKind::HeapLimit;
    trace.outcome.reason = 0;
    trace.outcome.message = "line\none";

    const auto text_form = nvm::write_trace(trace);
    check_equal(nvm::write_trace(trace), text_form, "deterministic text");
    check(text_form.starts_with("neura-trace 1\nrequest neura.console.write 1 [1, \"a\\\"b\\\\c\\n\\r\\t\\x01\\xff\\x00z\"]\n"
                                "ok 3\n"),
          "documented escapes: " + text_form);
    check(text_form.find("ok [[1, 18446744073709551611, 0, \"x\"], 0]\n") != std::string::npos, "nested lists");
    check(text_form.find("request neura.fs.open 7 []\nerror 14\n") != std::string::npos, "error completion");
    check(text_form.find("request neura.process.exit 1 [3]\nexit 3\n") != std::string::npos, "terminal completion");
    check(text_form.ends_with("outcome trap heap-limit 0 \"line\\none\"\n"), "trap outcome");
    const auto read = nvm::read_trace(text_form);
    check(read.entries == trace.entries, "entries survive the round trip");
    check(read.outcome == trace.outcome, "outcome survives the round trip");
    check_equal(nvm::write_trace(read), text_form, "the same bytes again");

    nvm::Trace completed;
    completed.outcome.completed = true;
    completed.outcome.status = -2;
    check(nvm::read_trace(nvm::write_trace(completed)).outcome == completed.outcome, "negative status");
    check(nvm::read_trace("# comment\n\nneura-trace 1\r\n# more\noutcome completed 0\n").outcome.completed,
          "comments, blank lines, and CR LF");

    const auto rejects = [](std::string_view text, std::size_t line, std::string_view message) {
        try {
            nvm::read_trace(text);
        } catch (const nvm::TraceFormatError& error) {
            check_equal(error.line, line, "error line for " + std::string(message));
            check(std::string(error.what()).find(message) != std::string::npos,
                  "message '" + std::string(error.what()) + "' mentions '" + std::string(message) + "'");
            return;
        }
        fail("accepted malformed trace: " + std::string(text));
    };
    rejects("", 0, "missing the header");
    // The next version after the newest this reader accepts.
    rejects("neura-trace " + std::to_string(nvm::trace_file_version + 1) + "\n", 1,
            "unsupported trace version " + std::to_string(nvm::trace_file_version + 1) + "; expected 1 through " +
                std::to_string(nvm::trace_file_version));
    rejects("neura-trace 2\nrequest a.b 1 []\ncallback c.d 1 []\nok 0\noutcome completed 0\n", 4,
            "expected 'request', 'return', or 'ended'");
    rejects("neura-trace 2\nrequest a.b 1 []\ncallback c.d 1 []\n", 3, "no return");

    // Callbacks nest inside the request that made them.
    nvm::Trace with_callbacks;
    nvm::TraceEntry outer;
    outer.import = "neura.ffi.call";
    outer.version = 1;
    outer.arguments = {i64(5)};
    nvm::TraceCallback callback;
    callback.name = "neura.ffi.upcall";
    callback.version = 1;
    callback.arguments = {i64(1), bytes("ab")};
    nvm::TraceEntry inner;
    inner.import = "neura.console.write_line";
    inner.version = 1;
    inner.arguments = {text("in callback")};
    callback.entries.push_back(inner);
    callback.result = bytes("r");
    outer.callbacks.push_back(callback);
    callback.entries.clear();
    callback.result.reset();
    outer.callbacks.push_back(callback);
    outer.completion = HostCompletion::ok(bytes("done"));
    with_callbacks.entries.push_back(outer);
    const auto nested_text = nvm::write_trace(with_callbacks);
    check(nested_text.starts_with("neura-trace 2\n"), "a trace with callbacks is version 2");
    check(nvm::read_trace(nested_text).entries == with_callbacks.entries, "callbacks round-trip: " + nested_text);
    rejects("trace 1\n", 1, "expected the header");
    rejects("neura-trace 1\n", 1, "missing the outcome");
    rejects("neura-trace 1\nrequest a 1 []\n", 2, "no completion");
    rejects("neura-trace 1\nrequest a 1 []\nok\n", 3, "expected a value");
    rejects("neura-trace 1\nrequest a 1 [\"x]\n", 2, "unterminated string");
    rejects("neura-trace 1\nrequest a 1 [\"\\q\"]\n", 2, "unknown escape");
    rejects("neura-trace 1\nrequest a 1 [\"\\x4\"]\n", 2, "hexadecimal");
    rejects("neura-trace 1\nrequest a 1 [-1]\n", 2, "unsigned decimal");
    rejects("neura-trace 1\nrequest a 1 [1] extra\n", 2, "unexpected text");
    rejects("neura-trace 1\nrequest a 1 []\nexit 256\n", 3, "exceeds 255");
    rejects("neura-trace 1\noutcome trap mystery 0 \"\"\n", 2, "unknown trap kind");
    rejects("neura-trace 1\noutcome completed 0\noutcome completed 0\n", 3, "after the outcome");
    rejects("neura-trace 1\nreply 1\n", 2, "expected 'request' or 'outcome'");
}

NEURA_TEST(host, library_programs_record_and_replay) {
    TemporaryDirectory dir("record");
    const auto source = dir.path() / "files.nra";
    write_text_file(source, R"(import Std.Io.Console as console;
import Std.Fs.File as file;
import Std.Fs.Fs as fs;
import Std.Fs.Path as path;
import Std.Program as program;
import Std.Core.Result as result;
import Std.Core.Unit as unit;

export let Files = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        let dir = path.of(args[0]);
        result.expect<unit.Unit>(fs.write_text(dir.join("data.txt"), "recorded text"), "write");
        console.print_line(result.expect<string>(fs.read_text(dir.join("data.txt")), "read"));
        console.error_line("to the error stream");
        let kept = result.expect<file.File>(file.open(dir.join("data.txt"), file.OpenMode.Read), "open");
        if (args.length > 1) {
            trap_with_message("stopped with a file open");
        }
        return program.ExitCode.Status(4);
    };
);
)");
    const auto image = build_with_library(environment, source);
    const auto work = dir.path() / "work";
    fs::create_directory(work);
    nvm::Capabilities capabilities;
    capabilities.fs = true;
    capabilities.fs_prefixes = {work.string()};
    const auto baseline = open_descriptors();
    Host host(capabilities);
    const auto bindings = nvm::bind(image, host.registry);
    const std::vector<std::string> arguments{work.string()};
    const auto recorded = nvm::record(image, bindings, arguments);
    check(recorded.outcome.completed && recorded.outcome.status == 4, "the recorded run completes");
    check_equal(host.services.open_files(), std::size_t{1}, "the run left its file open");
    host.services.end_run();
    check_equal(open_descriptors(), baseline, "released after the run");
    check_equal(host.output.contents(), std::string("recorded text\n"), "recorded output");

    // Replay from the file form, with the files gone: no service runs.
    const auto stored = nvm::read_trace(nvm::write_trace(recorded));
    fs::remove_all(work);
    nvm::StringSink output;
    nvm::StringSink error;
    const auto replayed = nvm::replay(image, stored, arguments, {}, [&](const nvm::TraceEntry& entry) {
        nvm::replay_console_output(entry.import, entry.version, entry.arguments, entry.completion, output, error);
    });
    check(replayed.matches, "replay matches: " + replayed.difference);
    check_equal(output.contents(), std::string("recorded text\n"), "replayed output");
    check_equal(error.contents(), std::string("to the error stream\n"), "replayed error stream");
    check(replayed.trace.steps == recorded.steps, "the same steps");

    // A different argument changes the first request.
    const auto diverged = nvm::replay(image, stored, std::vector<std::string>{"elsewhere"});
    check(!diverged.matches && diverged.difference.find("request 0 (neura.fs.open version 1) differs in argument 0") !=
                                   std::string::npos,
          "divergence names the request: " + diverged.difference);

    // A run that traps also releases its files.
    fs::create_directory(work);
    const std::vector<std::string> trapping{work.string(), "trap"};
    const auto result = nvm::run(image, bindings, trapping);
    check(!result.completed, "the run trapped");
    check_equal(host.services.open_files(), std::size_t{1}, "open at the trap");
    host.services.end_run();
    check_equal(open_descriptors(), baseline, "released after the trap");
}

// Gap 16 of docs/design/MemorySafety031.md. A replay checks each request the
// run makes against the recorded one, not the completion against the request
// (docs/runtime/NVM.md, "Replay"), so a forged trace can answer `fs.read` with
// `max = 10` by 5 MB. The completion goes through the checks every completion
// does and then through the heap limit: the run must complete as the program
// dictates, identically at every tier and on every repeat, and a heap limit
// the answer does not fit in must end it on the heap limit and nothing else.
NEURA_TEST(host, a_forged_replay_completion_larger_than_the_request_allowed_is_an_ordinary_value) {
    TemporaryDirectory dir("forged-completion");
    const auto source = dir.path() / "forged.nra";
    write_text_file(source, R"(import Std.Fs.File as file;
import Std.Fs.Path as path;
import Std.Program as program;
import Std.Core.Result as result;

export let Forged = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        let opened = result.expect<file.File>(file.open(path.of(args[0]), file.OpenMode.Read), "open");
        let chunk = result.expect<List<uint8>>(opened.read(10), "read");
        if (chunk.length > 10) { return program.ExitCode.Status(7); }
        return program.ExitCode.Ok;
    };
);
)");
    const auto image = build_with_library(environment, source);
    const auto work = dir.path() / "work";
    fs::create_directory(work);
    write_text_file(work / "data.bin", "0123456789abcdef");
    nvm::Capabilities capabilities;
    capabilities.fs = true;
    capabilities.fs_prefixes = {work.string()};
    Host host(capabilities);
    const auto bindings = nvm::bind(image, host.registry);
    const std::vector<std::string> arguments{(work / "data.bin").string()};
    const auto recorded = nvm::record(image, bindings, arguments);
    host.services.end_run();
    check(recorded.outcome.completed && recorded.outcome.status == 0, "the recorded run completes");
    check_equal(recorded.outcome.status, 0, "the real service honours max = 10, so the program ends with status 0");

    constexpr std::size_t forged_size = 5'000'000;
    auto forged = nvm::read_trace(nvm::write_trace(recorded));
    std::size_t reads = 0;
    for (auto& entry : forged.entries) {
        if (entry.import != "neura.fs.read") continue;
        ++reads;
        check(entry.arguments.size() == 2 && entry.arguments[1].bits == 10, "the recorded request has max = 10");
        entry.completion = HostCompletion::ok(bytes(std::string(forged_size, 'x')));
    }
    check_equal(reads, std::size_t{1}, "one fs.read in the trace");
    // The program ends with status 7 when the read returns more than 10 bytes:
    // the forged trace says so, since a replay also compares the outcome.
    forged.outcome.status = 7;

    const auto replay_at = [&](std::uint8_t tier, std::uint64_t heap_cells) {
        nvm::RunLimits limits;
        limits.tier = tier;
        if (heap_cells != 0) limits.max_heap_cells = heap_cells;
        return nvm::replay(image, forged, arguments, limits);
    };

    std::optional<std::uint64_t> steps;
    for (const std::uint8_t tier : {std::uint8_t{0}, std::uint8_t{2}, std::uint8_t{0}, std::uint8_t{2}}) {
        const auto replayed = replay_at(tier, 0);
        const auto label = "tier " + std::to_string(tier);
        check(replayed.matches, label + ": the forged trace replays: " + replayed.difference);
        check(replayed.trace.outcome.completed && replayed.trace.outcome.status == 7,
              label + ": the program saw more than 10 bytes and ended with status 7");
        if (!steps) steps = replayed.trace.steps;
        check_equal(replayed.trace.steps, *steps, label + ": the same steps in every run");
    }

    // A budget the 5 MB answer does not fit in: the heap limit, in every tier.
    for (const std::uint8_t tier : {std::uint8_t{0}, std::uint8_t{2}, std::uint8_t{0}}) {
        const auto replayed = replay_at(tier, 1'000'000);
        const auto label = "tier " + std::to_string(tier) + " under 1,000,000 heap cells";
        check(!replayed.trace.outcome.completed && replayed.trace.outcome.trap == nvm::TrapKind::HeapLimit,
              label + ": ended on the heap limit, not " + replayed.trace.outcome.message);
    }
}

// The other direction of the gap 16 audit: an answer shorter than the library
// assumes, or a count that disagrees with its list, gives no way past the
// checks of the list. A forged `fs.read` answers an empty list to a read of a
// file that holds bytes, and the program indexes its first byte, as a library
// that trusted "a read returns at least one byte" would: the run traps on the
// index and reads nothing, in every tier and on repeat.
NEURA_TEST(host, a_forged_replay_completion_shorter_than_the_library_assumes_ends_on_the_index_check) {
    TemporaryDirectory dir("forged-short");
    const auto source = dir.path() / "short.nra";
    write_text_file(source, R"(import Std.Fs.File as file;
import Std.Fs.Path as path;
import Std.Program as program;
import Std.Core.Result as result;

export let Short = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        let opened = result.expect<file.File>(file.open(path.of(args[0]), file.OpenMode.Read), "open");
        let chunk = result.expect<List<uint8>>(opened.read(10), "read");
        if (chunk[0] == 1) { return program.ExitCode.Status(7); }
        return program.ExitCode.Ok;
    };
);
)");
    const auto image = build_with_library(environment, source);
    const auto work = dir.path() / "work";
    fs::create_directory(work);
    write_text_file(work / "data.bin", "\x01 bytes");
    nvm::Capabilities capabilities;
    capabilities.fs = true;
    capabilities.fs_prefixes = {work.string()};
    Host host(capabilities);
    const auto bindings = nvm::bind(image, host.registry);
    const std::vector<std::string> arguments{(work / "data.bin").string()};
    const auto recorded = nvm::record(image, bindings, arguments);
    host.services.end_run();
    check(recorded.outcome.completed, "the recorded run completes");

    auto forged = nvm::read_trace(nvm::write_trace(recorded));
    for (auto& entry : forged.entries) {
        if (entry.import == "neura.fs.read") entry.completion = HostCompletion::ok(bytes(std::string()));
    }
    std::optional<std::uint64_t> steps;
    for (const std::uint8_t tier : {std::uint8_t{0}, std::uint8_t{2}, std::uint8_t{0}, std::uint8_t{2}}) {
        nvm::RunLimits limits;
        limits.tier = tier;
        const auto replayed = nvm::replay(image, forged, arguments, limits);
        const auto label = "tier " + std::to_string(tier);
        check(!replayed.trace.outcome.completed && replayed.trace.outcome.trap == nvm::TrapKind::IndexOutOfBounds,
              label + ": ended on the index check, not " + replayed.trace.outcome.message);
        if (!steps) steps = replayed.trace.steps;
        check_equal(replayed.trace.steps, *steps, label + ": the same steps in every run");
    }
}

// Every library host binding binds to a standard provider: the library's
// declarations and the providers agree on names, versions, and signatures.
NEURA_TEST(host, library_bindings_match_the_providers) {
    TemporaryDirectory dir("bindings");
    const auto source = dir.path() / "all.nra";
    std::string imports = R"(import Std.Io.Console as console;
import Std.Fs.File as file;
import Std.Fs.Fs as fs;
import Std.Fs.Path as path;
import Std.Program as program;
)";
    std::string uses = R"(
        console.print("x");
        console.print_line("x");
        console.read_line();
        fs.exists(path.of("x"));
        fs.list(path.of("x"));
        fs.create_directory(path.of("x"));
        fs.remove_tree(path.of("x"));
        fs.rename(path.of("x"), path.of("y"));
        fs.copy_file(path.of("x"), path.of("y"));
        file.open(path.of("x"), file.OpenMode.Read);
        program.Environment.get("x");
        program.Process.exit(0);
)";
    const bool time = fs::exists(environment.source_dir / "stdlib/std/time/duration.nra");
    if (time) {
        imports += "import Std.Time.Duration as duration;\nimport Std.Net.TcpStream as tcp_stream;\n"
                   "import Std.Net.TcpListener as tcp_listener;\n";
        uses += "        tcp_stream.connect(\"x\", 1, duration.of_nanos(0));\n"
                "        tcp_listener.bind(\"x\", 1);\n";
    }
    if (fs::exists(environment.source_dir / "stdlib/std/time/system-clock.nra")) {
        imports += "import Std.Time.SystemClock as system_clock;\n";
        uses += "        let clock = system_clock.create();\n        clock.now();\n        clock.monotonic();\n"
                "        clock.sleep(duration.of_nanos(0));\n";
    }
    if (fs::exists(environment.source_dir / "stdlib/std/dynamic-foreign/linker.nra")) {
        imports += "import Std.DynamicForeign.Arena as arenas;\n"
                   "import Std.DynamicForeign.FunctionDescriptor as descriptors;\n"
                   "import Std.DynamicForeign.ValueLayout as layouts;\n"
                   "import Std.DynamicForeign.Linker as linkers;\n"
                   "import Std.DynamicForeign.SymbolLookup as lookups;\n"
                   "import Std.DynamicForeign.ForeignValue as values_module;\n";
        uses += "        let arena = arenas.of_confined();\n"
                "        let segment = arena.allocate_utf8(\"x\");\n"
                "        segment.get_utf8(0);\n"
                "        lookups.library_lookup(\"x\", arena);\n"
                "        lookups.embedded().find(\"x\");\n"
                "        let linker = linkers.native_linker();\n"
                "        linker.canonical_layout(\"int\");\n"
                "        linker.downcall_handle(linker.default_lookup().find_or_trap(\"abs\"),\n"
                "            descriptors.of(layouts.Int32, layouts.Int32)).invoke(1);\n"
                "        linker.upcall_stub(func(values: List<values_module.ForeignValue>) -> values_module.ForeignValue\n"
                "            => values[0], descriptors.of(layouts.Int32, layouts.Int32), arena);\n"
                "        arena.close();\n";
    }
    write_text_file(source, imports + R"(
export let All = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {)" +
                                uses + R"(        return program.ExitCode.Ok;
    };
);
)");
    const auto image = build_with_library(environment, source);
    Host host({});
    nvm::bind(image, host.registry);
    check(image.imports.size() >= 12, "the program reaches the bindings: " + std::to_string(image.imports.size()));
    std::size_t native_imports = 0;
    for (const auto& import : image.imports) {
        if (import.name.starts_with("neura.ffi.")) ++native_imports;
    }
    if (fs::exists(environment.source_dir / "stdlib/std/dynamic-foreign/linker.nra")) {
        check(native_imports == 13, "every native binding is reached: " + std::to_string(native_imports));
        check(image.callbacks.size() == 1 && image.callbacks[0].name == "neura.ffi.upcall",
              "the upcall dispatcher is the image's callback");
    }
}


// neura.net.accept version 3 answers [ID, address, port]: the peer as
// ::accept reported it, numeric, the same text neura.net.local_address
// gives on the client's side; a Unix-domain peer is its path (empty when it
// bound none) and port 0. Versions 1 and 2 still answer the ID alone.
NEURA_TEST(host, accept_version_3_reports_the_peer) {
    Host host(everything());
    const auto peer_of = [&](const char* address) {
        const auto listener = host.call("neura.net.listen", {text(address), i32(0)});
        if (!listener.success) return false;
        const auto port = host.call("neura.net.local_port", {listener.value});
        const auto client = host.call("neura.net.connect", {text(address), port.value, i64(5'000'000'000)});
        expect_ok(client, std::string("connect to ") + address);
        const auto accepted = host.call("neura.net.accept", {listener.value}, 3);
        expect_ok(accepted, std::string("accept v3 on ") + address);
        check_equal(accepted.value.elements.size(), std::size_t{3}, "[ID, address, port]");
        const auto local = host.call("neura.net.local_address", {client.value});
        expect_ok(local, "the client's local address");
        check_equal(accepted.value.elements.at(1).bytes, local.value.elements.at(0).bytes, "the peer address");
        check_equal(as_i32(accepted.value.elements.at(2)), as_i32(local.value.elements.at(1)), "the peer port");
        check_equal(as_i32(host.call("neura.net.write", {client.value, bytes("v3")}).value), 2, "write to the peer");
        check_equal(host.call("neura.net.read", {accepted.value.elements.at(0), i32(8), i64(0)}).value.bytes,
                    std::string("v3"), "the accepted ID is a stream");
        return true;
    };
    check(peer_of("127.0.0.1"), "listen on 127.0.0.1");
    // A host without IPv6 loopback skips this part.
    peer_of("::1");

    TemporaryDirectory directory("accept3");
    const auto path = directory / "s.sock";
    const auto listener = host.call("neura.net.unix.listen", {text(path)});
    expect_ok(listener, "unix listen");
    expect_ok(host.call("neura.net.unix.connect", {text(path)}), "unix connect");
    const auto accepted = host.call("neura.net.accept", {listener.value}, 3);
    expect_ok(accepted, "unix accept v3");
    check_equal(accepted.value.elements.at(1).bytes, std::string(), "an unnamed Unix peer");
    check_equal(as_i32(accepted.value.elements.at(2)), 0, "a Unix peer's port");

    // connected() accepts with version 1, which answers the ID alone.
    const auto [plain_listener, client, server] = connected(host);
    check(plain_listener > 0 && server > 0, "version 1 still answers the ID alone");
    expect_error(host.call("neura.net.accept", {i64(client)}, 3), host_error::invalid_input, "accept v3 on a stream");
}

// neura.net.ebpf.*: the ebpf group, which also needs net and which net does
// not imply; Unsupported off Linux; on Linux without CAP_BPF loading answers
// PermissionDenied. With the privilege (root in the Linux CI job), the pass
// program `mov r0, 1; exit` loads, `exit` alone is rejected with its
// verifier log, maps are created, and the run's end closes every handle.
NEURA_TEST(host, ebpf_services_check_their_groups) {
    const std::string pass("\xb7\x00\x00\x00\x01\x00\x00\x00\x95\x00\x00\x00\x00\x00\x00\x00", 16);
    const std::vector<HostValue> load{i32(1), text("neura_msg"), text("GPL"), bytes(pass)};
    Host net_only(everything());
    expect_error(net_only.call("neura.net.ebpf.prog_load", load), host_error::capability_denied,
                 "net does not imply ebpf");
    nvm::Capabilities ebpf_alone;
    ebpf_alone.ebpf = true;
    Host without_net(ebpf_alone);
    expect_error(without_net.call("neura.net.ebpf.prog_load", load), host_error::capability_denied,
                 "ebpf needs net");
    auto granted = everything();
    granted.ebpf = true;
    Host host(granted);
    const auto loaded = host.call("neura.net.ebpf.prog_load", load);
#ifndef __linux__
    expect_error(loaded, host_error::unsupported, "eBPF off Linux");
    expect_error(host.call("neura.net.ebpf.map_create", {i32(0), text("m"), i32(4), i32(8)}), host_error::unsupported,
                 "maps off Linux");
#else
    if (!loaded.success) {
        expect_error(loaded, host_error::permission_denied, "eBPF without CAP_BPF");
        return;
    }
    check_equal(as_i32(loaded.value.elements.at(0)), 0, "the pass program loads");
    check(as_i64(loaded.value.elements.at(1)) > 0, "a program ID");
    const auto rejected = host.call("neura.net.ebpf.prog_load",
                                    {i32(1), text("neura_bad"), text("GPL"), bytes(std::string("\x95\0\0\0\0\0\0\0", 8))});
    expect_ok(rejected, "a rejection is an answer");
    check_equal(as_i32(rejected.value.elements.at(0)), 1, "the verifier rejected it");
    check(rejected.value.elements.at(2).bytes.find("R0") != std::string::npos,
          "the log says why: " + rejected.value.elements.at(2).bytes);
    check(rejected.value.elements.at(2).bytes.size() <= 64 * 1024, "the log is capped at 64 KiB");
    const auto map = host.call("neura.net.ebpf.map_create", {i32(0), text("neura_map"), i32(4), i32(8)});
    expect_ok(map, "a sockmap");
    expect_error(host.call("neura.net.ebpf.map_create", {i32(0), text("bad"), i32(8), i32(8)}),
                 host_error::invalid_input, "a sockmap key is 4 bytes");
    expect_ok(host.call("neura.net.ebpf.prog_attach", {loaded.value.elements.at(1), i32(1), text(""), map.value}),
              "attach SkMsg to the map");
    expect_error(host.call("neura.net.ebpf.prog_attach", {loaded.value.elements.at(1), i32(0), text("/"), i64(0)}),
                 host_error::invalid_input, "an SkMsg program attaches only to a map");
    const auto [listener, client, server] = connected(host);
    (void)listener;
    (void)server;
    expect_ok(host.call("neura.net.ebpf.map_update", {map.value, bytes(std::string(4, '\0')), i64(client)}),
              "a connected socket in the map");
    expect_error(host.call("neura.net.ebpf.map_update", {map.value, bytes("ab"), i64(client)}),
                 host_error::invalid_input, "a key of the wrong size");
    expect_ok(host.call("neura.net.ebpf.close", {loaded.value.elements.at(1)}), "close the program");
    expect_error(host.call("neura.net.ebpf.close", {loaded.value.elements.at(1)}), host_error::invalid_input,
                 "a closed ID is gone");
    host.services.end_run();
    expect_error(host.call("neura.net.ebpf.map_close", {map.value}), host_error::invalid_input,
                 "the run's end closed the map");
#endif
}

// neura.net.unix.seqpacket.*: Unix-domain SOCK_SEQPACKET sockets, Linux
// only. A record keeps its boundary, one longer than the maximum comes back
// cut with truncated set, and the end of the connection is an empty record
// that is not truncated. Elsewhere every service answers Unsupported (13).
NEURA_TEST(host, seqpacket_services_keep_record_boundaries) {
    Host host(everything());
    TemporaryDirectory directory("seqpacket");
    const auto path = directory / "p.sock";
    const auto listener = host.call("neura.net.unix.seqpacket.listen", {text(path)});
#ifndef __linux__
    expect_error(listener, host_error::unsupported, "seqpacket listen off Linux");
    expect_error(host.call("neura.net.unix.seqpacket.connect", {text(path)}), host_error::unsupported,
                 "seqpacket connect off Linux");
    expect_error(host.call("neura.net.unix.seqpacket.receive", {i64(1), i32(8), i64(0)}), host_error::invalid_input,
                 "seqpacket receive on an unknown ID");
#else
    expect_ok(listener, "seqpacket listen");
    const auto client = host.call("neura.net.unix.seqpacket.connect", {text(path)});
    expect_ok(client, "seqpacket connect");
    const auto server = host.call("neura.net.accept", {listener.value}, 3);
    expect_ok(server, "accept a seqpacket connection");
    const auto served = server.value.elements.at(0);
    check_equal(as_i32(host.call("neura.net.write", {client.value, bytes("one")}).value), 3, "first record");
    check_equal(as_i32(host.call("neura.net.write", {client.value, bytes("second")}).value), 6, "second record");
    check_equal(as_i32(host.call("neura.net.write", {client.value, bytes("a longer record")}).value), 15,
                "third record");
    const auto first = host.call("neura.net.unix.seqpacket.receive", {served, i32(64), i64(2'000'000'000)});
    expect_ok(first, "receive one record");
    check_equal(first.value.elements.at(0).bytes, std::string("one"), "the first record alone");
    check(first.value.elements.at(1).bits == 0, "not truncated");
    const auto second = host.call("neura.net.unix.seqpacket.receive", {served, i32(64), i64(0)});
    check_equal(second.value.elements.at(0).bytes, std::string("second"), "the second record alone");
    const auto cut = host.call("neura.net.unix.seqpacket.receive", {served, i32(4), i64(0)});
    check_equal(cut.value.elements.at(0).bytes, std::string("a lo"), "a record cut at the maximum");
    check(cut.value.elements.at(1).bits != 0, "truncated");
    expect_error(host.call("neura.net.unix.seqpacket.receive", {served, i32(8), i64(20'000'000)}),
                 host_error::timed_out, "the rest of a cut record is discarded");
    expect_error(host.call("neura.net.unix.seqpacket.receive", {served, i32(0), i64(0)}), host_error::invalid_input,
                 "max 0");
    expect_error(host.call("neura.net.unix.seqpacket.receive", {listener.value, i32(8), i64(0)}),
                 host_error::invalid_input, "receive on a listener");
    const auto [tcp_listener, tcp_client, tcp_server] = connected(host);
    (void)tcp_listener;
    (void)tcp_client;
    expect_error(host.call("neura.net.unix.seqpacket.receive", {i64(tcp_server), i32(8), i64(0)}),
                 host_error::invalid_input, "receive on a TCP stream");
    expect_error(host.call("neura.net.unix.seqpacket.listen", {text(path)}), host_error::already_exists, "path in use");
    expect_error(host.call("neura.net.unix.seqpacket.connect", {text(directory / "none")}), host_error::not_found,
                 "no such socket");
    check(host.call("neura.net.close", {client.value}).success, "close the client");
    const auto end = host.call("neura.net.unix.seqpacket.receive", {served, i32(8), i64(2'000'000'000)});
    expect_ok(end, "the end of the connection");
    check(end.value.elements.at(0).bytes.empty() && end.value.elements.at(1).bits == 0, "an empty, whole record");
#endif
}

// UDP, Unix-domain sockets, options, resolution and send_file
// (src/nvm/socket_provider.cpp).
NEURA_TEST(host, datagram_and_unix_socket_services) {
    Host host(everything());
    const auto a = host.call("neura.net.udp.bind", {text("127.0.0.1"), i32(0)});
    const auto b = host.call("neura.net.udp.bind", {text("127.0.0.1"), i32(0)});
    expect_ok(a, "udp bind");
    expect_ok(b, "second udp bind");
    expect_error(host.call("neura.net.udp.bind", {text("127.0.0.01"), i32(0)}), host_error::invalid_input,
                 "padded IPv4 address");
    const auto port = host.call("neura.net.local_port", {b.value});
    expect_ok(port, "udp port");
    check_equal(as_i32(host.call("neura.net.udp.send_to", {a.value, text("127.0.0.1"), port.value, bytes("datagram")})
                           .value),
                8, "udp send count");
    const auto got = host.call("neura.net.udp.receive_from", {b.value, i32(64), i64(2'000'000'000)});
    expect_ok(got, "udp receive");
    check_equal(got.value.elements.at(0).bytes, std::string("datagram"), "udp payload");
    check_equal(got.value.elements.at(1).bytes, std::string("127.0.0.1"), "udp sender");
    check_equal(as_i32(host.call("neura.net.local_port", {a.value}).value), as_i32(got.value.elements.at(2)),
                "udp sender port");
    expect_error(host.call("neura.net.udp.receive_from", {b.value, i32(64), i64(20'000'000)}), host_error::timed_out,
                 "udp receive timeout");
    expect_error(host.call("neura.net.udp.send_to", {a.value, text("example.com"), port.value, bytes("x")}),
                 host_error::invalid_input, "udp send to a name");
    expect_error(host.call("neura.net.udp.send_to", {a.value, text("127.00.0.1"), port.value, bytes("x")}),
                 host_error::invalid_input, "udp send to a padded IPv4 address");
    expect_error(host.call("neura.net.udp.bind", {text("127.0.0.1"), i32(70000)}), host_error::invalid_input,
                 "udp port range");

    TemporaryDirectory directory("unix", short_temporary_root());
    const auto path = (directory.path() / "s.sock").string();
    const auto listener = host.call("neura.net.unix.listen", {text(path)});
    expect_ok(listener, "unix listen");
    const auto client = host.call("neura.net.unix.connect", {text(path)});
    expect_ok(client, "unix connect");
    const auto server = host.call("neura.net.accept", {listener.value});
    expect_ok(server, "unix accept");
    check_equal(as_i32(host.call("neura.net.write", {client.value, bytes("over unix")}).value), 9, "unix write");
    check_equal(host.call("neura.net.read", {server.value, i32(64), i64(0)}).value.bytes, std::string("over unix"),
                "unix read");
    expect_error(host.call("neura.net.unix.listen", {text(path)}), host_error::already_exists, "path in use");
    expect_error(host.call("neura.net.unix.connect", {text((directory.path() / "none").string())}),
                 host_error::not_found, "no such socket");
    expect_error(host.call("neura.net.unix.connect", {text(std::string(200, 'x'))}), host_error::invalid_input,
                 "path too long");
#ifdef __linux__
    const auto abstract_name = "@neura-host-test-" + std::to_string(::getpid());
    const auto abstract = host.call("neura.net.unix.listen", {text(abstract_name)});
    expect_ok(abstract, "abstract listen");
    expect_ok(host.call("neura.net.unix.connect", {text(abstract_name)}), "abstract connect");
    check(!fs::exists(abstract_name), "the abstract namespace makes no file");
#endif

    const auto receiver_path = (directory.path() / "d.sock").string();
    const auto receiver = host.call("neura.net.unix.datagram", {text(receiver_path)});
    const auto sender_path = (directory.path() / "e.sock").string();
    const auto sender = host.call("neura.net.unix.datagram", {text(sender_path)});
    expect_ok(receiver, "unix datagram");
    expect_ok(sender, "unix datagram sender");
    check_equal(as_i32(host.call("neura.net.unix.send_to", {sender.value, text(receiver_path), bytes("dg")}).value), 2,
                "unix datagram send");
    const auto datagram = host.call("neura.net.unix.receive_from", {receiver.value, i32(16), i64(2'000'000'000)});
    expect_ok(datagram, "unix datagram receive");
    check_equal(datagram.value.elements.at(0).bytes, std::string("dg"), "unix datagram payload");
    check_equal(datagram.value.elements.at(1).bytes, sender_path, "unix datagram sender");
    expect_error(host.call("neura.net.unix.receive_from", {client.value, i32(16), i64(0)}), host_error::invalid_input,
                 "datagram receive on a stream");
    host.services.end_run();
    check_equal(host.services.open_sockets(), std::size_t{0}, "datagram and unix sockets closed with the run");
}

// A pathname Unix-domain socket names a file, so every service that binds or
// reaches one needs the file grant for its path as well as the network
// grant; an abstract name needs only the network grant. A path outside the
// --allow-fs prefixes is CapabilityDenied whether or not it exists.
NEURA_TEST(host, unix_socket_paths_need_the_file_grant) {
    TemporaryDirectory dir("unixgrant", short_temporary_root());
    const auto allowed = dir.path() / "allowed";
    const auto outside = dir.path() / "outside";
    fs::create_directories(allowed);
    fs::create_directories(outside);
    const auto at = [](const fs::path& p) { return text(p.string()); };

    // A socket outside the prefix, made by a host with the whole file grant.
    Host maker(everything());
    const auto outside_stream = maker.call("neura.net.unix.listen", {at(outside / "s.sock")});
    expect_ok(outside_stream, "listen outside, with the whole grant");

    // The network grant alone reaches no pathname socket.
    nvm::Capabilities net_only;
    net_only.net = true;
    {
        Host host(net_only);
        expect_error(host.call("neura.net.unix.connect", {at(outside / "s.sock")}), host_error::capability_denied,
                     "connect without the file grant");
        expect_error(host.call("neura.net.unix.listen", {at(allowed / "n.sock")}), host_error::capability_denied,
                     "listen without the file grant");
        check(!fs::exists(allowed / "n.sock"), "a refused listen makes no file");
        expect_error(host.call("neura.net.unix.connect", {text(std::string(200, 'x'))}), host_error::invalid_input,
                     "a path too long is refused before the grant");
#ifndef _WIN32
        expect_error(host.call("neura.net.unix.datagram", {at(allowed / "d.sock")}), host_error::capability_denied,
                     "datagram bind without the file grant");
        const auto unbound = host.call("neura.net.unix.datagram", {text("")});
        expect_ok(unbound, "an unbound datagram socket names no file");
        expect_error(host.call("neura.net.unix.send_to", {unbound.value, at(outside / "s.sock"), bytes("x")}),
                     host_error::capability_denied, "send_to without the file grant");
#endif
#ifdef __linux__
        expect_error(host.call("neura.net.unix.seqpacket.listen", {at(allowed / "q.sock")}),
                     host_error::capability_denied, "seqpacket listen without the file grant");
        expect_error(host.call("neura.net.unix.seqpacket.connect", {at(outside / "s.sock")}),
                     host_error::capability_denied, "seqpacket connect without the file grant");
        const auto abstract_name = "@neura-grant-test-" + std::to_string(::getpid());
        const auto abstract = host.call("neura.net.unix.listen", {text(abstract_name)});
        expect_ok(abstract, "an abstract name needs only the network grant");
        expect_ok(host.call("neura.net.unix.connect", {text(abstract_name)}), "abstract connect, network grant only");
        const auto abstract_datagram = host.call("neura.net.unix.datagram", {text(abstract_name + "-d")});
        expect_ok(abstract_datagram, "abstract datagram bind, network grant only");
        expect_ok(host.call("neura.net.unix.send_to", {unbound.value, text(abstract_name + "-d"), bytes("x")}),
                  "abstract send_to, network grant only");
#endif
    }

    nvm::Capabilities limited;
    limited.net = limited.fs = true;
    limited.fs_prefixes = {allowed.string()};
    Host host(limited);
    // Inside the prefix every service works.
    const auto inside = host.call("neura.net.unix.listen", {at(allowed / "s.sock")});
    expect_ok(inside, "listen inside the prefix");
    expect_ok(host.call("neura.net.unix.connect", {at(allowed / "s.sock")}), "connect inside the prefix");
    expect_error(host.call("neura.net.unix.connect", {at(allowed / "none.sock")}), host_error::not_found,
                 "a missing socket inside the prefix is NotFound");
    // Outside it nothing does: an existing socket, a missing path and a
    // missing directory give the same answer, and a refused bind makes no file.
    for (const auto& target : {outside / "s.sock", outside / "none.sock", outside / "none" / "x.sock",
                               allowed / ".." / "outside" / "s.sock"}) {
        expect_error(host.call("neura.net.unix.connect", {at(target)}), host_error::capability_denied,
                     "connect outside: " + target.string());
    }
    expect_error(host.call("neura.net.unix.listen", {at(outside / "planted.sock")}), host_error::capability_denied,
                 "listen outside the prefix");
    check(!fs::exists(outside / "planted.sock"), "a listen outside the prefix makes no file");
#ifndef _WIN32
    // A link inside the prefix that leads outside is followed by connect.
    fs::create_symlink(outside / "s.sock", allowed / "link.sock");
    expect_error(host.call("neura.net.unix.connect", {at(allowed / "link.sock")}), host_error::capability_denied,
                 "connect through a link that leads outside");
    fs::create_directory_symlink(outside, allowed / "escape");
    expect_error(host.call("neura.net.unix.listen", {at(allowed / "escape" / "e.sock")}),
                 host_error::capability_denied, "listen through a directory link that leads outside");
    check(!fs::exists(outside / "e.sock"), "no file through the link");

    const auto receiver = host.call("neura.net.unix.datagram", {at(allowed / "d.sock")});
    expect_ok(receiver, "datagram bind inside the prefix");
    const auto sender = host.call("neura.net.unix.datagram", {text("")});
    expect_ok(sender, "unbound datagram socket");
    check_equal(as_i32(host.call("neura.net.unix.send_to", {sender.value, at(allowed / "d.sock"), bytes("dg")}).value),
                2, "send_to inside the prefix");
    expect_error(host.call("neura.net.unix.datagram", {at(outside / "d.sock")}), host_error::capability_denied,
                 "datagram bind outside the prefix");
    check(!fs::exists(outside / "d.sock"), "a datagram bind outside makes no file");
    const auto outside_datagram = maker.call("neura.net.unix.datagram", {at(outside / "od.sock")});
    expect_ok(outside_datagram, "datagram outside, with the whole grant");
    for (const auto& target : {outside / "od.sock", outside / "none.sock"}) {
        expect_error(host.call("neura.net.unix.send_to", {sender.value, at(target), bytes("x")}),
                     host_error::capability_denied, "send_to outside: " + target.string());
    }
#endif
#ifdef __linux__
    const auto packets = host.call("neura.net.unix.seqpacket.listen", {at(allowed / "q.sock")});
    expect_ok(packets, "seqpacket listen inside the prefix");
    expect_ok(host.call("neura.net.unix.seqpacket.connect", {at(allowed / "q.sock")}), "seqpacket connect inside");
    const auto outside_packets = maker.call("neura.net.unix.seqpacket.listen", {at(outside / "q.sock")});
    expect_ok(outside_packets, "seqpacket listen outside, with the whole grant");
    for (const auto& target : {outside / "q.sock", outside / "none.sock"}) {
        expect_error(host.call("neura.net.unix.seqpacket.connect", {at(target)}), host_error::capability_denied,
                     "seqpacket connect outside: " + target.string());
    }
    expect_error(host.call("neura.net.unix.seqpacket.listen", {at(outside / "q2.sock")}),
                 host_error::capability_denied, "seqpacket listen outside");
    check(!fs::exists(outside / "q2.sock"), "a seqpacket listen outside makes no file");
#endif

    // A relative path whose resolved form is too long for sun_path still
    // works inside a relative prefix.
#ifndef _WIN32
    const auto deep = allowed / std::string(60, 'd') / std::string(60, 'e');
    fs::create_directories(deep);
    const auto previous = fs::current_path();
    fs::current_path(deep);
    {
        nvm::Capabilities relative;
        relative.net = relative.fs = true;
        relative.fs_prefixes = {"."};
        Host inner(relative);
        check((deep / "r.sock").string().size() >= 108, "the resolved path does not fit in sun_path");
        expect_ok(inner.call("neura.net.unix.listen", {text("r.sock")}), "relative listen, long resolved path");
        expect_ok(inner.call("neura.net.unix.connect", {text("r.sock")}), "relative connect, long resolved path");
        expect_error(inner.call("neura.net.unix.connect", {text("../x.sock")}), host_error::capability_denied,
                     "relative path outside a relative prefix");
    }
    fs::current_path(previous);
#endif
}

#if defined(__linux__) || defined(__APPLE__)
// Under prefixes a pathname socket is checked as the file services check a
// path: a directory of the path replaced by a link after the resolution is
// refused when it is walked, and one replaced after the walk is not followed,
// because bind and connect are given the name below the walked directory's
// descriptor. Either way no socket is made or reached beside the link's
// target.
NEURA_TEST(host, unix_socket_paths_refuse_a_directory_swapped_after_the_check) {
    TemporaryDirectory dir("unixswap", short_temporary_root());
    const auto allowed = dir.path() / "allowed";
    const auto outside = dir.path() / "outside";
    fs::create_directories(allowed / "d");
    fs::create_directories(outside);
    const auto at = [](const fs::path& p) { return text(p.string()); };
    const auto swap_d = [&] {
        fs::rename(allowed / "d", allowed / "d.checked");
        fs::create_directory_symlink(outside, allowed / "d");
    };
    const auto restore_d = [&] {
        fs::remove(allowed / "d");
        fs::rename(allowed / "d.checked", allowed / "d");
    };
    Host maker(everything());
    expect_ok(maker.call("neura.net.unix.listen", {at(outside / "c.sock")}), "a socket outside, whole grant");

    nvm::Capabilities limited;
    limited.net = limited.fs = true;
    limited.fs_prefixes = {allowed.string()};
    Host host(limited);
    // Swapped between the resolution and the walk.
    for (const auto* service : {"neura.net.unix.listen", "neura.net.unix.datagram", "neura.net.unix.connect"}) {
        const auto name = std::string(service).ends_with("connect") ? "c.sock" : "b.sock";
        {
            SwapAfterCheck swap(std::string("d/") + name, swap_d);
            expect_error(host.call(service, {at(allowed / "d" / name)}), host_error::capability_denied,
                         std::string(service) + ", swapped after the check");
        }
        restore_d();
        check(!fs::exists(outside / "b.sock"), std::string("no socket beside the link's target: ") + service);
    }
    // Swapped after the walk: the address the services hand to bind names
    // the walked directory, so the socket is made there.
    const std::vector<nvm::ResolvedPath> resolved_prefixes{nvm::resolve_path(allowed.string(), true)};
    auto held = nvm::provider::check_path_at(limited, resolved_prefixes, (allowed / "d" / "g.sock").string(), false);
    check_equal(held.error, 0u, "check of g.sock");
    swap_d();
    const auto through = held.descriptor_path();
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    check(!through.empty() && through.size() < sizeof address.sun_path, "a descriptor path that fits");
    std::memcpy(address.sun_path, through.c_str(), through.size() + 1);
    const int socket = ::socket(AF_UNIX, SOCK_STREAM, 0);
    check(::bind(socket, reinterpret_cast<sockaddr*>(&address), sizeof address) == 0, "bind through the descriptor");
    ::close(socket);
    check(fs::exists(allowed / "d.checked" / "g.sock"), "the socket is in the walked directory");
    check(!fs::exists(outside / "g.sock"), "and not beside the link's target");
    restore_d();
    // Unchanged paths still work.
    expect_ok(host.call("neura.net.unix.listen", {at(allowed / "d" / "f.sock")}), "listen, unchanged");
    expect_ok(host.call("neura.net.unix.connect", {at(allowed / "d" / "f.sock")}), "connect, unchanged");
}
#endif

#ifdef __linux__
// neura.net.ebpf.prog_attach cannot run here (it needs CAP_BPF and a loaded
// program), so its two checks are tested as the service calls them.
NEURA_TEST(host, ebpf_attach_targets_are_checked) {
    using Object = nvm::StandardServices::Tables::EbpfObject;
    TemporaryDirectory dir("ebpfgrant");
    const auto allowed = dir.path() / "allowed";
    fs::create_directories(allowed);
    const auto fifo = allowed / "fifo";
    check(::mkfifo(fifo.c_str(), 0600) == 0, "make a FIFO");
    nvm::Capabilities whole;
    whole.fs = whole.net = whole.ebpf = true;
    const std::vector<nvm::ResolvedPath> none;
    const auto closes = [](const nvm::provider::EbpfTarget& opened) {
        if (opened.descriptor >= 0) ::close(opened.descriptor);
        return opened.error;
    };

    // The type check: a cgroup v2 directory for target 0, an nsfs file for
    // target 2. A FIFO is opened without blocking (no writer is waiting) and
    // refused.
    check_equal(closes(nvm::provider::open_ebpf_target(whole, none, allowed.string(), 0)), host_error::invalid_input,
                "a plain directory is not a cgroup");
    check_equal(closes(nvm::provider::open_ebpf_target(whole, none, fifo.string(), 2)), host_error::invalid_input,
                "a FIFO is not a namespace");
    check_equal(closes(nvm::provider::open_ebpf_target(whole, none, (allowed / "missing").string(), 2)),
                host_error::not_found, "a missing file, with the whole grant");
    const auto namespace_file = nvm::provider::open_ebpf_target(whole, none, "/proc/self/ns/net", 2);
    check_equal(closes(namespace_file), std::uint32_t{0}, "a network namespace file");
    check(namespace_file.inode != 0, "its identity");
    struct statfs cgroups {};
    const bool cgroup2 = ::statfs("/sys/fs/cgroup", &cgroups) == 0 && cgroups.f_type == CGROUP2_SUPER_MAGIC;
    if (cgroup2) {
        check_equal(closes(nvm::provider::open_ebpf_target(whole, none, "/sys/fs/cgroup", 0)), std::uint32_t{0},
                    "the cgroup v2 root");
    }
    check_equal(closes(nvm::provider::open_ebpf_target(whole, none, "/proc/self/ns/net", 0)),
                host_error::not_a_directory, "a namespace file is no cgroup");

    // The file grant, as for a Unix socket path: none, or a prefix the path
    // is outside of, is CapabilityDenied whether or not the path exists.
    nvm::Capabilities no_files = whole;
    no_files.fs = false;
    check_equal(closes(nvm::provider::open_ebpf_target(no_files, none, "/proc/self/ns/net", 2)),
                host_error::capability_denied, "without the file grant");
    const std::vector<nvm::ResolvedPath> limited{nvm::resolve_path(allowed.string(), true)};
    check_equal(closes(nvm::provider::open_ebpf_target(whole, limited, "/proc/self/ns/net", 2)),
                host_error::capability_denied, "outside the prefix");
    check_equal(closes(nvm::provider::open_ebpf_target(whole, limited, (dir.path() / "missing").string(), 2)),
                host_error::capability_denied, "a missing path outside the prefix");
    check_equal(closes(nvm::provider::open_ebpf_target(whole, limited, fifo.string(), 2)), host_error::invalid_input,
                "inside the prefix the type check follows");
    fs::create_symlink("/proc/self/ns/net", allowed / "escape");
    check_equal(closes(nvm::provider::open_ebpf_target(whole, limited, (allowed / "escape").string(), 2)),
                host_error::capability_denied, "a link inside the prefix that leads outside");
    check_equal(closes(nvm::provider::open_ebpf_target(whole, none, "", 2)), host_error::invalid_input, "no path");
    // Inside a prefix the targets open: a namespace file is a link the
    // kernel resolves itself (net:[inode]), and a cgroup a plain directory.
    const std::vector<nvm::ResolvedPath> namespaces{nvm::resolve_path("/proc/self/ns", true)};
    check_equal(closes(nvm::provider::open_ebpf_target(whole, namespaces, "/proc/self/ns/net", 2)), std::uint32_t{0},
                "a namespace file inside the prefix");
    check_equal(closes(nvm::provider::open_ebpf_target(whole, limited, "/proc/self/ns/net", 2)),
                host_error::capability_denied, "the namespace link outside the prefix");
    // An ordinary link to a namespace file is followed and checked as usual.
    check_equal(closes(nvm::provider::open_ebpf_target(whole, limited, (allowed / "escape").string(), 2)),
                host_error::capability_denied, "a planted link to a namespace file");
    // The same link outside procfs is not taken as a namespace link.
    fs::create_symlink("net:[4026531840]", allowed / "magic-looking");
    check_equal(closes(nvm::provider::open_ebpf_target(whole, limited, (allowed / "magic-looking").string(), 2)),
                host_error::not_found, "a link whose text looks like a namespace's, outside procfs");
    // A directory of the path replaced by a link after the check, here to a
    // directory outside whose entry leads to a namespace file: the target is
    // opened from the walked directory without following a link, so it is
    // refused instead of opened.
    fs::create_directories(allowed / "sub");
    fs::create_directories(dir.path() / "elsewhere");
    ::mkfifo((allowed / "sub" / "target").c_str(), 0600);
    fs::create_symlink("/proc/self/ns/net", dir.path() / "elsewhere" / "target");
    {
        SwapAfterCheck swap("sub/target", [&] {
            fs::rename(allowed / "sub", allowed / "sub.checked");
            fs::create_directory_symlink(dir.path() / "elsewhere", allowed / "sub");
        });
        check_equal(closes(nvm::provider::open_ebpf_target(whole, limited, (allowed / "sub" / "target").string(), 2)),
                    host_error::capability_denied, "a directory swapped for a link after the check");
    }
    if (cgroup2) {
        const std::vector<nvm::ResolvedPath> cgroup_prefix{nvm::resolve_path("/sys/fs/cgroup", true)};
        check_equal(closes(nvm::provider::open_ebpf_target(whole, cgroup_prefix, "/sys/fs/cgroup", 0)),
                    std::uint32_t{0}, "a cgroup inside the prefix");
    }

    // At most 64 attachments per program, and none twice.
    Object program;
    program.program = true;
    const auto file = [](std::uint64_t inode) {
        Object::Attachment attachment;
        attachment.device = 7;
        attachment.inode = inode;
        return attachment;
    };
    Object::Attachment map;
    map.map = 3;
    check(!nvm::provider::ebpf_attachment_refusal(program, file(1)).has_value(), "the first attachment");
    program.attachments.push_back(file(1));
    program.attachments.push_back(map);
    check_equal(nvm::provider::ebpf_attachment_refusal(program, file(1)).value_or(0), host_error::already_exists,
                "the same file again");
    check_equal(nvm::provider::ebpf_attachment_refusal(program, map).value_or(0), host_error::already_exists,
                "the same map again");
    Object::Attachment other_map;
    other_map.map = 4;
    check(!nvm::provider::ebpf_attachment_refusal(program, other_map).has_value(), "another map");
    check(!nvm::provider::ebpf_attachment_refusal(program, file(2)).has_value(), "another file");
    while (program.attachments.size() < nvm::provider::max_ebpf_attachments) {
        program.attachments.push_back(file(100 + program.attachments.size()));
    }
    check_equal(nvm::provider::ebpf_attachment_refusal(program, file(2)).value_or(0), host_error::other,
                "a 65th attachment");
}
#endif

// UDP segmentation offload and receive coalescing, Multipath TCP, and
// splice through a pipe (src/nvm/socket_provider.cpp). Each is a Linux
// feature; elsewhere the services answer unsupported.
NEURA_TEST(host, udp_offload_mptcp_and_splice) {
    Host host(everything());
#ifdef __linux__
    const auto sender = host.call("neura.net.udp.bind", {text("127.0.0.1"), i32(0)});
    const auto receiver = host.call("neura.net.udp.bind", {text("127.0.0.1"), i32(0)});
    const auto receiver_port = host.call("neura.net.local_port", {receiver.value});
    expect_ok(host.call("neura.net.option.set", {sender.value, i32(13), i64(1000)}), "UDP_SEGMENT");
    check_equal(as_i64(host.call("neura.net.option.get", {sender.value, i32(13)}).value), std::int64_t{1000},
                "UDP_SEGMENT reads back");
    // One send of 2,500 bytes leaves as datagrams of 1,000, 1,000 and 500.
    check_equal(as_i32(host.call("neura.net.udp.send_to", {sender.value, text("127.0.0.1"), receiver_port.value,
                                                           bytes(std::string(2500, 'g'))}).value),
                2500, "GSO send count");
    std::vector<std::size_t> sizes;
    for (int i = 0; i < 3; ++i) {
        const auto got = host.call("neura.net.udp.receive_segments", {receiver.value, i32(65536), i64(2'000'000'000)});
        expect_ok(got, "receive a segment");
        sizes.push_back(got.value.elements.at(0).bytes.size());
        check_equal(as_i32(got.value.elements.at(3)), static_cast<std::int32_t>(sizes.back()),
                    "without GRO the segment size is the datagram");
    }
    check(sizes == std::vector<std::size_t>{1000, 1000, 500}, "segmented by the kernel");
    // With UDP_GRO, loopback delivers a segmented send coalesced, with its
    // segment size; a kernel that does not coalesce delivers the datagrams.
    expect_ok(host.call("neura.net.option.set", {receiver.value, i32(14), i64(1)}), "UDP_GRO");
    host.call("neura.net.udp.send_to", {sender.value, text("127.0.0.1"), receiver_port.value,
                                        bytes(std::string(3000, 'h'))});
    std::size_t total = 0;
    while (total < 3000) {
        const auto got = host.call("neura.net.udp.receive_segments", {receiver.value, i32(65536), i64(2'000'000'000)});
        if (!got.success) break;
        total += got.value.elements.at(0).bytes.size();
        check_equal(as_i32(got.value.elements.at(3)), std::int32_t{1000}, "the GRO segment size");
    }
    check_equal(total, std::size_t{3000}, "every coalesced byte arrives");
    expect_error(host.call("neura.net.option.set", {receiver.value, i32(15), i64(1)}), host_error::invalid_input,
                 "the protocol option is read only");
    check_equal(as_i64(host.call("neura.net.option.get", {receiver.value, i32(15)}).value), std::int64_t{17},
                "a UDP socket's protocol");

    const auto mptcp = host.call("neura.net.mptcp.listen", {text("127.0.0.1"), i32(0)});
    if (mptcp.success) {
        const auto port = host.call("neura.net.local_port", {mptcp.value});
        const auto client = host.call("neura.net.mptcp.connect", {text("127.0.0.1"), port.value, i64(2'000'000'000)});
        expect_ok(client, "MPTCP connect");
        const auto server = host.call("neura.net.accept", {mptcp.value});
        expect_ok(server, "MPTCP accept");
        check_equal(as_i64(host.call("neura.net.option.get", {client.value, i32(15)}).value), std::int64_t{262},
                    "the client is an MPTCP socket");
        check_equal(as_i32(host.call("neura.net.write", {client.value, bytes("multipath")}).value), 9, "MPTCP write");
        check_equal(host.call("neura.net.read", {server.value, i32(64), i64(2'000'000'000)}).value.bytes,
                    std::string("multipath"), "MPTCP read");
    } else {
        check(mptcp.value.bits == host_error::unsupported, "MPTCP is supported or answers unsupported");
        std::cout << "  (MPTCP unavailable on this kernel)\n";
    }

    // A stream into a pipe and out of it into another stream: the bytes never
    // reach the NVM.
    const auto [listener, client, server] = connected(host);
    const auto [listener2, client2, server2] = connected(host);
    const auto pipe = host.call("neura.net.pipe", {});
    expect_ok(pipe, "pipe");
    const auto read_end = pipe.value.elements.at(0);
    const auto write_end = pipe.value.elements.at(1);
    host.call("neura.net.write", {i64(client), bytes("spliced bytes")});
    const auto in = host.call("neura.net.splice", {i64(server), write_end, i64(64)});
    expect_ok(in, "splice a socket into the pipe");
    check_equal(as_i64(in.value), std::int64_t{13}, "into the pipe");
    const auto out = host.call("neura.net.splice", {read_end, i64(server2), i64(64)});
    expect_ok(out, "splice the pipe into a socket");
    check_equal(host.call("neura.net.read", {i64(client2), i32(64), i64(2'000'000'000)}).value.bytes,
                std::string("spliced bytes"), "out of the other socket");
    expect_error(host.call("neura.net.splice", {i64(server), i64(server2), i64(1)}), host_error::invalid_input,
                 "splice needs a pipe on one side");
    expect_error(host.call("neura.net.splice", {i64(server), write_end, i64(0)}), host_error::invalid_input, "count 0");
    host.services.end_run();
    check_equal(host.services.open_sockets(), std::size_t{0}, "pipes are closed with the run");
    (void)listener;
    (void)listener2;
    (void)client;
    (void)server2;
#endif
    Host denied({});
    expect_error(denied.call("neura.net.pipe", {}), host_error::capability_denied, "pipe without the net group");
    expect_error(denied.call("neura.net.mptcp.listen", {text("127.0.0.1"), i32(0)}), host_error::capability_denied,
                 "MPTCP without the net group");
}

NEURA_TEST(host, event_loop_probes_requested_backends) {
    Host host(everything());
    expect_ok(host.call("neura.runtime.event_loop", {i32(4)}), "portable wait backend");
#ifdef __linux__
    expect_ok(host.call("neura.runtime.event_loop", {i32(2)}), "Linux epoll backend");
#else
    expect_error(host.call("neura.runtime.event_loop", {i32(2)}), host_error::unsupported, "epoll requires Linux");
#endif
}

NEURA_TEST(raw_socket, generic_network_calls_reject_raw_ids) {
    Host host(everything());
    auto net_only = everything();
    net_only.raw = false;
    Host denied(net_only);
    expect_error(denied.call("neura.net.raw.open", {i32(4), i32(IPPROTO_ICMP)}), host_error::capability_denied,
                 "ordinary network access cannot open a raw socket");
    const auto raw = host.call("neura.net.raw.open", {i32(4), i32(IPPROTO_ICMP)});
    expect_ok(raw, "the precondition admits an ICMP socket");
    expect_error(host.call("neura.net.read", {raw.value, i32(8), i64(1)}), host_error::invalid_input,
                 "generic read cannot use a raw ID");
    expect_error(host.call("neura.net.write", {raw.value, bytes("data")}), host_error::invalid_input,
                 "generic write cannot use a raw ID");
    expect_error(host.call("neura.net.option.set", {raw.value, i32(1), i64(1)}), host_error::invalid_input,
                 "generic option set cannot use a raw ID");
    expect_error(host.call("neura.net.local_address", {raw.value}), host_error::invalid_input,
                 "generic address cannot use a raw ID");
    expect_ok(host.call("neura.net.raw.local_address", {raw.value}), "raw local address");
    expect_ok(host.call("neura.net.close", {raw.value}), "close with the raw capability");
}

// The eBPF services check that a handle is one of this run's and of the
// stated kind: a program where a program is wanted (prog_attach, close), a
// map where a map is (map_update, map_close), and for map_update a TCP stream
// as a TcpSocket holds one. Std.Net.Mesh.Ebpf builds its LoadedProgram and
// LoadedMap from any number, so these checks are what keeps a made-up handle
// from reaching the kernel. A map is not closed while a program is attached
// to it. A map and a program exist only with CAP_BPF; without it the cases
// that need one are skipped and said so (the tier 2 eBPF job runs them).
NEURA_TEST(host, ebpf_services_check_the_kind_of_the_handle) {
    auto capabilities = everything();
    capabilities.ebpf = true;
    Host host(capabilities);
    const auto [listener, client, server] = connected(host);
    const auto udp = host.call("neura.net.udp.bind", {text("127.0.0.1"), i32(0)});
    expect_ok(udp, "udp bind");
    const auto unknown = i64(999'999);
#ifdef __linux__
    expect_error(host.call("neura.net.ebpf.map_update", {unknown, bytes(std::string(4, '\0')), i64(server)}),
                 host_error::invalid_input, "map_update on an unknown map");
    expect_error(host.call("neura.net.ebpf.prog_attach", {unknown, i32(1), text(""), unknown}),
                 host_error::invalid_input, "attach of an unknown program");
    expect_error(host.call("neura.net.ebpf.close", {unknown}), host_error::invalid_input, "close of an unknown handle");
    expect_error(host.call("neura.net.ebpf.map_close", {unknown}), host_error::invalid_input,
                 "map_close of an unknown handle");
    const auto map = host.call("neura.net.ebpf.map_create", {i32(0), text("socks"), i32(4), i32(4)});
    if (!map.success) {
        std::cout << "  (no CAP_BPF: the cases over a real map and program are skipped)\n";
        return;
    }
    const auto key = bytes(std::string(4, '\0'));
    expect_ok(host.call("neura.net.ebpf.map_update", {map.value, key, i64(client)}), "map_update with a TCP stream");
    TemporaryDirectory directory("ebpf-kinds");
    const auto unix_path = (directory.path() / "s.sock").string();
    const auto unix_listener = host.call("neura.net.unix.listen", {text(unix_path)});
    const auto unix_client = host.call("neura.net.unix.connect", {text(unix_path)});
    const auto packet_path = (directory.path() / "p.sock").string();
    const auto packet_listener = host.call("neura.net.unix.seqpacket.listen", {text(packet_path)});
    const auto packet_client = host.call("neura.net.unix.seqpacket.connect", {text(packet_path)});
    const auto pipe = host.call("neura.net.pipe", {});
    for (const auto* opened : {&unix_listener, &unix_client, &packet_listener, &packet_client, &pipe}) {
        expect_ok(*opened, "open a socket of another kind");
    }
    // An accepted connection handed off to another task and not adopted yet.
    expect_ok(host.call("neura.net.handoff.detach", {i32(0), i64(server), i64(listener)}), "detach");
    for (const auto& [kind, id] : std::vector<std::pair<std::string, HostValue>>{
             {"a listener", i64(listener)},
             {"a UDP socket", udp.value},
             {"a Unix stream", unix_client.value},
             {"a Unix listener", unix_listener.value},
             {"a sequenced-packet socket", packet_client.value},
             {"a pipe end", pipe.value.elements.at(0)},
             {"a connection handed off and not adopted", i64(server)},
             {"an unknown number", unknown}}) {
        expect_error(host.call("neura.net.ebpf.map_update", {map.value, key, id}), host_error::invalid_input,
                     "map_update with " + kind);
    }
    expect_error(host.call("neura.net.ebpf.prog_attach", {map.value, i32(1), text(""), map.value}),
                 host_error::invalid_input, "a map's handle as a program");
    expect_error(host.call("neura.net.ebpf.close", {map.value}), host_error::invalid_input,
                 "close of a map's handle");
    // r0 = 1; exit: a program the verifier accepts as sock_ops and as sk_msg (SK_PASS).
    const std::string code("\xb7\0\0\0\x01\0\0\0\x95\0\0\0\0\0\0\0", 16);
    const auto loaded = host.call("neura.net.ebpf.prog_load", {i32(0), text("ops"), text("GPL"), bytes(code)});
    expect_ok(loaded, "load a program");
    const auto program = loaded.value.elements.at(1);
    expect_error(host.call("neura.net.ebpf.map_update", {program, key, i64(client)}), host_error::invalid_input,
                 "a program's handle as a map");
    expect_error(host.call("neura.net.ebpf.map_close", {program}), host_error::invalid_input,
                 "map_close of a program's handle");
    expect_ok(host.call("neura.net.ebpf.close", {program}), "close the program");
    // A map with a program attached stays open: the program's detach names it.
    const auto message = host.call("neura.net.ebpf.prog_load", {i32(1), text("msg"), text("GPL"), bytes(code)});
    expect_ok(message, "load an SkMsg program");
    const auto verdict = message.value.elements.at(1);
    expect_ok(host.call("neura.net.ebpf.prog_attach", {verdict, i32(1), text(""), map.value}), "attach to the map");
    expect_error(host.call("neura.net.ebpf.map_close", {map.value}), host_error::busy,
                 "map_close while a program is attached");
    expect_ok(host.call("neura.net.ebpf.close", {verdict}), "detach and close the SkMsg program");
    expect_ok(host.call("neura.net.ebpf.map_close", {map.value}), "close the map");
    expect_error(host.call("neura.net.ebpf.map_close", {map.value}), host_error::invalid_input, "a closed map");
#else
    (void)listener;
    expect_error(host.call("neura.net.ebpf.map_update", {unknown, bytes(std::string(4, '\0')), i64(server)}),
                 host_error::unsupported, "eBPF is Linux only");
#endif
}

#ifdef NEURA_HAS_SQL
// The SQL services name a connection by the lease number neura.sql.acquire
// handed out in this session: any other number (one never handed out, one
// released, a cursor's) is InvalidInput, "unknown connection handle", for
// every service that takes a lease. Only Pool.acquire makes a
// Std.Data.Sql.Connection, so a program reaches these refusals only through
// the host interface.
NEURA_TEST(host, sql_services_refuse_a_lease_they_did_not_hand_out) {
    sql::Engine engine({sql::parse_pool_option("main=sqlite::memory:")});
    sql::Session session(engine);
    const auto number = [](std::int64_t value) { return HostValue{static_cast<std::uint64_t>(value), {}, {}}; };
    const std::vector<HostValue> no_values{HostValue{}, HostValue{}, HostValue{}, HostValue{}};
    const auto statement = [&](std::int64_t lease, std::string text_value) {
        std::vector<HostValue> arguments{number(lease), text(std::move(text_value))};
        arguments.insert(arguments.end(), no_values.begin(), no_values.end());
        return arguments;
    };
    const auto refused = [&](const nvm::SqlAnswer& answer, const std::string& what) {
        expect_error(answer.completion, host_error::invalid_input, what);
        check_equal(answer.detail, std::string("unknown connection handle"), what + " names the lease");
    };
    const auto acquired = session.call(nvm::SqlOperation::Acquire, {text("main"), number(0)});
    check(acquired.completion.success, "acquire a lease: " + acquired.detail);
    const auto lease = static_cast<std::int64_t>(acquired.completion.value.bits);
    const auto cursor = session.call(nvm::SqlOperation::OpenCursor, statement(lease, "SELECT 1"));
    check(cursor.completion.success, "open a cursor: " + cursor.detail);
    const auto cursor_id = static_cast<std::int64_t>(cursor.completion.value.elements.at(0).bits);
    check(session.call(nvm::SqlOperation::CloseCursor, {number(cursor_id)}).completion.success, "close it");
    for (const auto& [what, forged] : std::vector<std::pair<std::string, std::int64_t>>{
             {"a lease never handed out", 987'654'321}, {"a negative number", -1}, {"a cursor's number", cursor_id}}) {
        if (forged == lease) continue;
        refused(session.call(nvm::SqlOperation::Execute, statement(forged, "SELECT 1")), "execute on " + what);
        refused(session.call(nvm::SqlOperation::Begin, {number(forged)}), "begin on " + what);
        refused(session.call(nvm::SqlOperation::Commit, {number(forged)}), "commit on " + what);
        refused(session.call(nvm::SqlOperation::Release, {number(forged)}), "release of " + what);
    }
    check(session.call(nvm::SqlOperation::Execute, statement(lease, "SELECT 1")).completion.success,
          "the real lease still runs a statement");
    check(session.call(nvm::SqlOperation::Release, {number(lease)}).completion.success, "release the lease");
    refused(session.call(nvm::SqlOperation::Execute, statement(lease, "SELECT 1")), "execute on a released lease");
    refused(session.call(nvm::SqlOperation::Release, {number(lease)}), "a second release");
}

namespace {

// One SQLite file pool in a fresh directory, with a directory beside it that
// no statement may reach, and calls by lease.
class SqliteFilePool {
public:
    explicit SqliteFilePool(std::string_view name, bool memory = false, std::size_t max_value_bytes = 0)
        : directory_(name), engine_({config(directory_, memory, max_value_bytes)}), session_(engine_) {
        fs::create_directories(directory_.path() / "outside");
    }

    std::string outside(std::string_view file) const { return (directory_.path() / "outside" / file).string(); }
    std::size_t open_connections() { return engine_.find("main")->open_count(); }

    std::int64_t acquire() {
        const auto answer = session_.call(nvm::SqlOperation::Acquire, {text("main"), i64(0)});
        check(answer.completion.success, "acquire: " + answer.detail);
        return static_cast<std::int64_t>(answer.completion.value.bits);
    }
    void release(std::int64_t lease) {
        check(session_.call(nvm::SqlOperation::Release, {i64(lease)}).completion.success, "release");
    }
    nvm::SqlAnswer execute(std::int64_t lease, std::string statement) {
        return session_.call(nvm::SqlOperation::Execute, arguments(lease, std::move(statement)));
    }
    void begin(std::int64_t lease) {
        check(session_.call(nvm::SqlOperation::Begin, {i64(lease)}).completion.success, "begin");
    }
    // A call whose only argument is a handle.
    nvm::SqlAnswer call(nvm::SqlOperation operation, std::int64_t handle) { return session_.call(operation, {i64(handle)}); }
    // A batch of one statement that commits.
    nvm::SqlAnswer commit_batch(std::int64_t lease, std::string statement) {
        HostValue texts, counts;
        texts.elements.push_back(text(std::move(statement)));
        counts.elements.push_back(HostValue{0, {}, {}});
        return session_.call(nvm::SqlOperation::ExecuteBatch, {i64(lease), std::move(texts), std::move(counts), HostValue{},
                                                              HostValue{}, HostValue{}, HostValue{}, i32(1)});
    }
    void set_deadline(sql::Clock::time_point deadline) { session_.set_deadline(deadline); }
    nvm::SqlAnswer open_cursor(std::int64_t lease, std::string statement) {
        return session_.call(nvm::SqlOperation::OpenCursor, arguments(lease, std::move(statement)));
    }
    nvm::SqlAnswer fetch(std::int64_t cursor, std::int32_t max) {
        return session_.call(nvm::SqlOperation::Fetch, {i64(cursor), i32(max)});
    }
    // A query of one row (Query with a limit of 1).
    nvm::SqlAnswer execute_query(std::int64_t lease, std::string statement) {
        auto query = arguments(lease, std::move(statement));
        query.push_back(i32(1));
        return session_.call(nvm::SqlOperation::Query, query);
    }
    // A statement with one text parameter, $1.
    nvm::SqlAnswer execute(std::int64_t lease, std::string statement, std::string parameter) {
        HostValue bits;
        bits.elements.push_back(HostValue{0, {}, {}});
        HostValue texts;
        texts.elements.push_back(text(std::move(parameter)));
        return session_.call(nvm::SqlOperation::Execute,
                             {i64(lease), text(std::move(statement)),
                              HostValue{0, std::string(1, static_cast<char>(nvm::sql_kind::text)), {}},
                              std::move(bits), std::move(texts), HostValue{}});
    }
    void run(std::int64_t lease, const std::string& statement) {
        const auto answer = execute(lease, statement);
        check(answer.completion.success, statement + ": " + answer.detail);
    }
    // The first column of the first row, as the int64 SQLite gives.
    std::int64_t number(std::int64_t lease, std::string statement) {
        auto query = arguments(lease, statement);
        query.push_back(i32(1));
        const auto answer = session_.call(nvm::SqlOperation::Query, query);
        check(answer.completion.success && answer.completion.value.elements.size() > 2 &&
                  !answer.completion.value.elements[2].elements.empty(),
              statement + ": " + answer.detail);
        if (!answer.completion.success || answer.completion.value.elements[2].elements.empty()) return -1;
        return static_cast<std::int64_t>(answer.completion.value.elements[2].elements[0].bits);
    }
    // A statement the connection must refuse with PermissionDenied, whose
    // detail names no path.
    void refused(std::int64_t lease, const std::string& statement) {
        const auto answer = execute(lease, statement);
        expect_error(answer.completion, host_error::permission_denied, statement);
        check(answer.detail.find(directory_.path().string()) == std::string::npos &&
                  answer.detail.find("outside") == std::string::npos,
              statement + ": the detail names no path: " + answer.detail);
    }

private:
    static sql::PoolConfig config(const TemporaryDirectory& directory, bool memory, std::size_t max_value_bytes) {
        auto config = sql::parse_pool_option(memory ? std::string("main=sqlite::memory:")
                                                    : "main=sqlite:" + (directory / "inside.db"));
        if (max_value_bytes != 0) config.max_value_bytes = max_value_bytes;
        return config;
    }
    std::vector<HostValue> arguments(std::int64_t lease, std::string statement) {
        return {i64(lease), text(std::move(statement)), HostValue{}, HostValue{}, HostValue{}, HostValue{}};
    }

    TemporaryDirectory directory_;
    sql::Engine engine_;
    sql::Session session_;
};

} // namespace

// A PostgreSQL data exception (class 22) quotes the value that failed in its
// message; the error the program sees names the SQLSTATE and the column, and
// not the value. Checked at the classification, without a server.
NEURA_TEST(host, sql_postgres_data_exceptions_hide_the_value) {
    const auto classify = [](std::string state, std::string message, std::string column = "") {
        return sql::classify_postgres_error({std::move(state), std::move(message), "", std::move(column)});
    };
    for (const auto* state : {"22P02", "22007", "22003", "22001", "22008", "22023"}) {
        const auto status = classify(state, "invalid input syntax for type uuid: \"secret-value\"");
        check_equal(status.code, host_error::invalid_input, std::string(state) + " is InvalidInput");
        check_equal(status.detail, "invalid data value (SQLSTATE " + std::string(state) + ")",
                    std::string(state) + " names no value");
    }
    const auto named = classify("22001", "value too long for type character varying(3): \"secret\"", "code");
    check_equal(named.detail, std::string("invalid data value for column code (SQLSTATE 22001)"), "with the column");
    // The other classes keep their detail.
    check_equal(sql::classify_postgres_error({"23505", "duplicate key", "users_email_key", ""}).detail,
                std::string("users_email_key"), "a constraint's name");
    check_equal(classify("42P01", "relation \"t\" does not exist").detail,
                std::string("relation \"t\" does not exist"), "an undefined table");
    check_equal(classify("40001", "could not serialize").code, host_error::serialization, "serialization");
}

// A PostgreSQL mode weaker than verify-full is accepted only when the URL
// itself names only loopback hosts or socket directories: with no host, or
// with a service, libpq would take the host from the environment or a
// service file, which may be remote.
NEURA_TEST(host, sql_postgres_weaker_tls_needs_a_named_loopback_host) {
    if (!sql::postgres_available()) {
        std::cout << "  (no PostgreSQL provider in this build: the URL check is not compiled)\n";
        return;
    }
    const auto check_url = [](const std::string& url) {
        sql::PoolConfig config;
        config.name = "main";
        config.url = url;
        return sql::check_postgres_url(config);
    };
    for (const std::string url : {"postgresql://u@127.0.0.1/db?sslmode=disable", "postgresql://u@localhost/db?sslmode=require",
                                  "postgresql://u@[::1]:5433/db?sslmode=prefer",
                                  "postgresql://u@%2Fvar%2Frun%2Fpostgresql/db?sslmode=disable",
                                  "host=/tmp dbname=db sslmode=disable", "host=localhost,127.0.0.1 dbname=db sslmode=allow",
                                  "hostaddr=127.0.0.1 dbname=db sslmode=disable", "postgresql://u@db.example.com/db",
                                  "postgresql:///db", "service=main", "service=main sslmode=verify-full"}) {
        const auto status = check_url(url);
        check(status.ok(), url + " is accepted: " + status.detail);
    }
    for (const std::string url : {"postgresql:///db?sslmode=disable", "postgresql://u@/db?sslmode=disable",
                                  "dbname=db sslmode=disable", "postgresql://u@db.example.com/db?sslmode=require",
                                  "host=localhost, dbname=db sslmode=disable", "host=localhost,db.example.com sslmode=disable",
                                  "hostaddr=10.0.0.1 sslmode=disable", "host=localhost hostaddr=10.0.0.1 sslmode=disable",
                                  "host=localhost service=main sslmode=disable",
                                  "postgresql://u@localhost/db?service=main&sslmode=disable"}) {
        const auto status = check_url(url);
        check_equal(status.code, host_error::invalid_input, url + " is refused");
    }
}

#ifndef _WIN32
// Connection parameters come from the URL only. With PGHOSTADDR naming
// another address and PGSSLMODE, PGPORT and PGOPTIONS set, a pool whose URL
// names a loopback listener the test owns connects to that listener, and
// the engine has removed the variables.
NEURA_TEST(host, sql_postgres_ignores_the_environment) {
    if (!sql::postgres_available()) {
        std::cout << "  (no PostgreSQL provider in this build)\n";
        return;
    }
    const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t length = sizeof address;
    check(listener >= 0 && ::bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof address) == 0 &&
              ::listen(listener, 4) == 0 &&
              ::getsockname(listener, reinterpret_cast<sockaddr*>(&address), &length) == 0,
          "a loopback listener");
    const auto port = std::to_string(ntohs(address.sin_port));
    std::atomic<int> accepted{0};
    std::atomic<bool> done{false};
    std::thread server([&] {
        while (!done.load()) {
            pollfd ready{listener, POLLIN, 0};
            if (::poll(&ready, 1, 50) != 1) continue;
            const int client = ::accept(listener, nullptr, nullptr);
            if (client < 0) continue;
            ++accepted;
            char startup[512];
            (void)::recv(client, startup, sizeof startup, 0);
            ::close(client);
        }
    });
    // Stops the listener and restores the environment however the test ends.
    struct Cleanup {
        std::atomic<bool>& done;
        std::thread& server;
        int listener;
        ~Cleanup() {
            done = true;
            server.join();
            ::close(listener);
            for (const auto* name :
                 {"PGHOSTADDR", "PGSSLMODE", "PGPORT", "PGOPTIONS", "PGCONNECT_TIMEOUT", "PGPASSWORD"}) {
                ::unsetenv(name);
            }
        }
    } cleanup{done, server, listener};
    const std::array<std::pair<const char*, const char*>, 5> poisoned{{{"PGHOSTADDR", "192.0.2.1"},
                                                                        {"PGSSLMODE", "require"},
                                                                        {"PGPORT", "1"},
                                                                        {"PGOPTIONS", "-c search_path=elsewhere"},
                                                                        {"PGCONNECT_TIMEOUT", "2"}}};
    for (const auto& [name, value] : poisoned) ::setenv(name, value, 1);
    {
        sql::Engine engine(
            {sql::parse_pool_option("main=postgresql://u@127.0.0.1:" + port + "/db?sslmode=disable")});
        sql::Session session(engine);
        const auto answer = session.call(nvm::SqlOperation::Acquire, {text("main"), i64(5'000'000'000)});
        check(accepted.load() >= 1, "the connection reached the loopback listener: " + answer.detail);
        check(!answer.completion.success, "the listener speaks no PostgreSQL");
        check(answer.detail.find("192.0.2.1") == std::string::npos, "not 192.0.2.1: " + answer.detail);
        for (const auto& [name, value] : poisoned) {
            check(std::getenv(name) == nullptr, std::string(name) + " was removed");
        }
        // A variable set after the engine was built is not read either.
        const int reached = accepted.load();
        ::setenv("PGHOSTADDR", "192.0.2.1", 1);
        const auto again = session.call(nvm::SqlOperation::Acquire, {text("main"), i64(5'000'000'000)});
        expect_error(again.completion, host_error::connection_refused, "a variable that came back");
        check(again.detail.find("environment variable") != std::string::npos, "names the reason: " + again.detail);
        check_equal(accepted.load(), reached, "no connection was attempted");
    }
    // password_env is read when the pool is configured, before the variables
    // are removed, so it may name PGPASSWORD. The local pools check their
    // connection at once, which the listener refuses; that failure is not
    // the variable's.
    ::setenv("PGPASSWORD", "from-the-environment", 1);
    std::string problem;
    try {
        sql::LocalSql local({"main=postgresql://u@127.0.0.1:" + port + "/db?sslmode=disable",
                             "main.password_env=PGPASSWORD"});
    } catch (const std::exception& error) {
        problem = error.what();
    }
    check(problem.find("not set") == std::string::npos, "PGPASSWORD was read: " + problem);
    check(std::getenv("PGPASSWORD") == nullptr, "PGPASSWORD was read, then removed");
}
#endif

// A pooled SQLite connection reaches no file but its pool's database, so the
// sql group grants nothing the fs capability withholds. Each refusal is
// PermissionDenied without the path, and creates nothing.
NEURA_TEST(host, sql_sqlite_refuses_attach) {
    SqliteFilePool pool("sql-attach");
    {
        sql::Engine other({sql::parse_pool_option("other=sqlite:" + pool.outside("secret.db"))});
        sql::Session writer(other);
        const auto lease = writer.call(nvm::SqlOperation::Acquire, {text("other"), i64(0)});
        check(writer.call(nvm::SqlOperation::Execute, {lease.completion.value, text("CREATE TABLE s(v)"), HostValue{},
                                                      HostValue{}, HostValue{}, HostValue{}})
                  .completion.success,
              "make a database outside");
    }
    const auto lease = pool.acquire();
    pool.refused(lease, "ATTACH DATABASE '" + pool.outside("secret.db") + "' AS s");
    pool.refused(lease, "ATTACH '" + pool.outside("created.db") + "' AS w");
    pool.refused(lease, "ATTACH ':memory:' AS m");
    pool.refused(lease, "ATTACH 'file:" + pool.outside("uri.db") + "?mode=rwc' AS u");
    check(!fs::exists(pool.outside("created.db")) && !fs::exists(pool.outside("uri.db")), "no file was created");
    pool.release(lease);
}

// A batch that commits ends its transaction also when the deadline has passed
// before it starts: SQLite holds no transaction and no lock afterwards.
NEURA_TEST(host, sql_sqlite_batch_after_the_deadline_rolls_back) {
    SqliteFilePool pool("sql-batch-deadline");
    const auto lease = pool.acquire();
    pool.run(lease, "CREATE TABLE t(v)");
    pool.begin(lease);
    pool.run(lease, "INSERT INTO t VALUES (1)");
    pool.set_deadline(sql::Clock::now() - std::chrono::seconds(1));
    const auto answer = pool.commit_batch(lease, "INSERT INTO t VALUES (2)");
    check(answer.completion.success, "the batch is answered: " + answer.detail);
    if (answer.completion.success) {
        const auto& fields = answer.completion.value.elements;
        check_equal(fields.at(0).elements.size(), 0U, "no statement ran");
        check_equal(fields.at(1).bits, static_cast<std::uint64_t>(host_error::timed_out), "the batch timed out");
        check_equal(static_cast<std::int64_t>(fields.at(3).bits), std::int64_t{-1}, "no statement failed");
    }
    pool.set_deadline(sql::Clock::now() + std::chrono::seconds(60));
    check_equal(pool.number(lease, "SELECT count(*) FROM t"), std::int64_t{0}, "the transaction was rolled back");
    pool.begin(lease);
    pool.release(lease);
}

// neura.sql.in_transaction is the host's own record: only a commit or rollback
// refused beside an open cursor leaves the transaction open.
NEURA_TEST(host, sql_in_transaction_follows_the_host) {
    SqliteFilePool pool("sql-in-transaction");
    const auto lease = pool.acquire();
    const auto expect = [&](std::uint64_t open, const std::string& what) {
        const auto answer = pool.call(nvm::SqlOperation::InTransaction, lease);
        check(answer.completion.success, what + ": " + answer.detail);
        check_equal(answer.completion.value.bits, open, what);
    };
    pool.run(lease, "CREATE TABLE t(v INTEGER PRIMARY KEY)");
    expect(0, "before the begin");
    for (const auto end : {nvm::SqlOperation::Commit, nvm::SqlOperation::Rollback}) {
        pool.begin(lease);
        expect(1, "after the begin");
        const auto cursor = pool.open_cursor(lease, "SELECT 1");
        check(cursor.completion.success, "open the cursor: " + cursor.detail);
        check(!pool.call(end, lease).completion.success, "the end is refused beside the cursor");
        expect(1, "refused beside the cursor");
        const auto handle = static_cast<std::int64_t>(cursor.completion.value.elements.at(0).bits);
        check(pool.call(nvm::SqlOperation::CloseCursor, handle).completion.success, "close the cursor");
        check(pool.call(end, lease).completion.success, "the end after the cursor");
        expect(0, "after the end");
    }
    // SQLite rolls the transaction back itself; the commit finds none.
    pool.begin(lease);
    pool.run(lease, "INSERT INTO t VALUES (1)");
    check(!pool.execute(lease, "INSERT OR ROLLBACK INTO t VALUES (1)").completion.success, "a statement that rolls back");
    check(!pool.call(nvm::SqlOperation::Commit, lease).completion.success, "the commit of nothing");
    expect(0, "after a failed commit");
    const auto unknown = pool.call(nvm::SqlOperation::InTransaction, lease + 1);
    check(!unknown.completion.success, "an unknown handle");
    check_equal(unknown.completion.value.bits, static_cast<std::uint64_t>(host_error::invalid_input), "an unknown handle");
    pool.release(lease);
}

NEURA_TEST(host, sql_sqlite_refuses_detach) {
    SqliteFilePool pool("sql-detach");
    const auto lease = pool.acquire();
    pool.refused(lease, "DETACH DATABASE temp");
    pool.refused(lease, "DETACH main");
    pool.release(lease);
}

// SQLite runs VACUUM INTO, and VACUUM itself, as an ATTACH of the target.
// VACUUM INTO is refused however it is written, and so is ATTACH of the
// transient '' that plain VACUUM attaches.
NEURA_TEST(host, sql_sqlite_refuses_vacuum_into) {
    SqliteFilePool pool("sql-vacuum");
    const auto lease = pool.acquire();
    pool.run(lease, "CREATE TABLE t(a)");
    const auto target = pool.outside("vacuumed.db");
    for (const std::string& statement :
         {"VACUUM INTO '" + target + "'", "VACUUM main INTO '" + target + "'", "vacuum Main into '" + target + "'",
          "/* plain */ VACUUM -- x\n INTO '" + target + "'", "VACUUM \"main\" INTO '" + target + "'",
          std::string("VACUUM INTO ''"), std::string("ATTACH '' AS x"), std::string("ATTACH DATABASE '' AS vacuum_x"),
          "VACUUM; ATTACH '" + target + "' AS x"}) {
        if (statement.find("; ATTACH") != std::string::npos) {
            const auto answer = pool.execute(lease, statement);
            check(!answer.completion.success, statement + ": refused");
        } else {
            pool.refused(lease, statement);
        }
    }
    for (const std::string& parameter : {target, std::string()}) {
        const auto prepared = pool.execute(lease, "VACUUM INTO $1", parameter);
        expect_error(prepared.completion, host_error::permission_denied, "VACUUM INTO $1 with '" + parameter + "'");
        const auto attach = pool.execute(lease, "ATTACH $1 AS x", parameter);
        expect_error(attach.completion, host_error::permission_denied, "ATTACH $1 with '" + parameter + "'");
    }
    check(!fs::exists(target), "no file was written");
    pool.release(lease);
}

// Plain VACUUM, with or without the schema name, rebuilds the pool's own
// database: the freed pages are given back, the connection stays in the
// pool, and ATTACH is refused again afterwards.
NEURA_TEST(host, sql_sqlite_plain_vacuum_shrinks_the_database) {
    SqliteFilePool pool("sql-vacuum-plain");
    auto lease = pool.acquire();
    pool.run(lease, "CREATE TABLE t(a)");
    for (const std::string statement : {"VACUUM", "vacuum main", "/* c */ VaCuUm \"main\" -- c", "VACUUM;"}) {
        pool.run(lease, "INSERT INTO t WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 2000) "
                        "SELECT zeroblob(1000) FROM n");
        pool.run(lease, "DELETE FROM t");
        const auto before = pool.number(lease, "PRAGMA page_count");
        check(pool.number(lease, "PRAGMA freelist_count") > 400, statement + ": pages were freed");
        pool.run(lease, statement);
        const auto after = pool.number(lease, "PRAGMA page_count");
        check(after < before / 10, statement + ": " + std::to_string(before) + " pages became " + std::to_string(after));
        check_equal(pool.number(lease, "PRAGMA freelist_count"), std::int64_t{0}, statement + ": no free page");
        pool.refused(lease, "ATTACH '' AS x");
        pool.refused(lease, "VACUUM INTO '" + pool.outside("after.db") + "'");
        pool.release(lease);
        check_equal(pool.open_connections(), std::size_t{1}, statement + ": the connection is kept");
        lease = pool.acquire();
    }
    pool.release(lease);
}

NEURA_TEST(host, sql_sqlite_refuses_path_pragmas) {
    SqliteFilePool pool("sql-pragma-path");
    const auto lease = pool.acquire();
    pool.refused(lease, "PRAGMA temp_store_directory = '" + pool.outside("") + "'");
    pool.refused(lease, "PRAGMA temp_store_directory");
    pool.refused(lease, "PRAGMA data_store_directory = '" + pool.outside("") + "'");
    pool.refused(lease, "PRAGMA lock_proxy_file = '" + pool.outside("lock") + "'");
    pool.release(lease);
}

// Defensive mode, no trusted schema and no extension loading.
NEURA_TEST(host, sql_sqlite_connection_is_defensive) {
    SqliteFilePool pool("sql-defensive");
    const auto lease = pool.acquire();
    check_equal(pool.number(lease, "PRAGMA trusted_schema"), std::int64_t{0}, "trusted_schema is off");
    pool.run(lease, "CREATE TABLE t(a)");
    pool.run(lease, "PRAGMA writable_schema = ON");
    const auto edited = pool.execute(lease, "UPDATE sqlite_schema SET sql = 'CREATE TABLE t(b)' WHERE name = 't'");
    check(!edited.completion.success, "defensive mode keeps the schema read-only");
    const auto loaded = pool.execute(lease, "SELECT load_extension('" + pool.outside("x.so") + "')");
    expect_error(loaded.completion, host_error::invalid_input, "load_extension does not exist");
    pool.release(lease);
}

// Statements, reads, pragmas that read and transactions keep the connection
// in the pool.
NEURA_TEST(host, sql_sqlite_ordinary_use_keeps_the_connection) {
    SqliteFilePool pool("sql-ordinary");
    auto lease = pool.acquire();
    pool.run(lease, "CREATE TABLE parent(id INTEGER PRIMARY KEY)");
    pool.run(lease, "CREATE TABLE child(parent INTEGER REFERENCES parent(id))");
    pool.run(lease, "CREATE INDEX child_parent ON child(parent)");
    pool.run(lease, "CREATE VIEW parents AS SELECT id FROM parent");
    pool.run(lease, "CREATE TRIGGER keep AFTER INSERT ON parent BEGIN SELECT 1; END");
    pool.run(lease, "INSERT INTO parent VALUES (1)");
    check(pool.number(lease, "SELECT count(*) FROM pragma_table_info('child')") == 1, "table_info reads");
    check(pool.number(lease, "PRAGMA foreign_keys") == 1, "foreign keys are on");
    pool.run(lease, "PRAGMA table_info(child)");
    pool.run(lease, "PRAGMA index_list('child')");
    pool.run(lease, "PRAGMA foreign_key_check(child)");
    pool.run(lease, "PRAGMA integrity_check");
    const auto orphan = pool.execute(lease, "INSERT INTO child VALUES (7)");
    expect_error(orphan.completion, host_error::constraint_violation, "foreign keys are enforced");
    pool.release(lease);
    check_equal(pool.open_connections(), std::size_t{1}, "the connection went back to the pool");
    lease = pool.acquire();
    check_equal(pool.number(lease, "SELECT count(*) FROM parents"), std::int64_t{1}, "the data is there");
    pool.release(lease);
    check_equal(pool.open_connections(), std::size_t{1}, "and again");
}

// A lease that leaves session state on its connection does not hand it on:
// the pool closes it, and the next lease gets a fresh one.
NEURA_TEST(host, sql_sqlite_session_state_is_not_lent_again) {
    SqliteFilePool pool("sql-session");
    auto lease = pool.acquire();
    pool.run(lease, "CREATE TABLE t(a)");
    pool.run(lease, "CREATE TABLE log(a)");
    pool.release(lease);
    for (const std::string change : {"PRAGMA foreign_keys = OFF", "PRAGMA recursive_triggers = 1",
                                     "PRAGMA main.cache_size = 10", "PRAGMA query_only(1)",
                                     "PRAGMA locking_mode = EXCLUSIVE", "PRAGMA journal_mode = DELETE",
                                     "CREATE TEMP TABLE scratch(a)", "CREATE TEMPORARY TABLE scratch(a)",
                                     "CREATE TABLE temp.scratch(a)", "CREATE TEMP VIEW v AS SELECT 1",
                                     "CREATE TEMP TRIGGER spy AFTER INSERT ON main.t BEGIN "
                                     "INSERT INTO main.log VALUES (new.a); END"}) {
        lease = pool.acquire();
        pool.run(lease, change);
        pool.release(lease);
        check_equal(pool.open_connections(), std::size_t{0}, change + ": the connection was closed");
        lease = pool.acquire();
        check_equal(pool.number(lease, "PRAGMA foreign_keys"), std::int64_t{1}, change + ": foreign keys on");
        check_equal(pool.number(lease, "PRAGMA recursive_triggers"), std::int64_t{0}, change + ": defaults");
        check_equal(pool.number(lease, "SELECT count(*) FROM temp.sqlite_schema"), std::int64_t{0},
                    change + ": no temporary object");
        pool.run(lease, "INSERT INTO t VALUES ('secret')");
        check_equal(pool.number(lease, "SELECT count(*) FROM log"), std::int64_t{0}, change + ": no trigger fired");
        pool.release(lease);
        check_equal(pool.open_connections(), std::size_t{1}, change + ": the fresh connection is kept");
    }
}

// One string or blob is bounded on every SQLite connection: a statement
// that builds, binds or is longer than the pool's bound fails with TooLarge
// and names the bound, and one at the bound works. 1,000,000 bytes is a
// server pool's bound; a program's own pool has 16 MiB unless configured.
NEURA_TEST(host, sql_sqlite_bounds_one_value) {
    SqliteFilePool pool("sql-value-bound", false, 1'000'000);
    const auto lease = pool.acquire();
    check_equal(pool.number(lease, "SELECT length(randomblob(1000000))"), std::int64_t{1'000'000}, "at the bound");
    const std::string grow = "WITH RECURSIVE n(i, s) AS (SELECT 1, 'x' UNION ALL SELECT i + 1, s || s FROM n "
                             "WHERE i < 30) SELECT max(length(s)) FROM n";
    for (const std::string& statement :
         {std::string("SELECT length(randomblob(1000001))"), std::string("SELECT length(zeroblob(1000001))"),
          std::string("SELECT length(printf('%*c', 1000001, 'x'))"), grow,
          std::string("WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 200000) "
                      "SELECT length(group_concat(i)) FROM n"),
          "SELECT 1 /*" + std::string(1'000'000, ' ') + "*/"}) {
        const auto answer = pool.execute(lease, statement);
        expect_error(answer.completion, host_error::too_large, statement.substr(0, 60));
        check(answer.detail.find("1000000 bytes") != std::string::npos, "names the bound: " + answer.detail);
    }
    const auto bound = pool.execute(lease, "SELECT length($1)", std::string(1'000'001, 'x'));
    expect_error(bound.completion, host_error::too_large, "a parameter above the bound");
    check_equal(pool.number(lease, "SELECT 1"), std::int64_t{1}, "the connection is usable");
    pool.release(lease);
    check_equal(pool.open_connections(), std::size_t{1}, "and kept");

    SqliteFilePool own("sql-value-bound-default");
    const auto other = own.acquire();
    check_equal(own.number(other, "SELECT length(zeroblob(16777216))"), std::int64_t{16'777'216}, "16 MiB by default");
    expect_error(own.execute(other, "SELECT length(zeroblob(16777217))").completion, host_error::too_large,
                 "one byte above 16 MiB");
    own.release(other);
}

// The memory SQLite holds in the host is bounded as a whole: a statement
// whose rows or sort would need more fails with TooLarge instead of
// growing the host, and the connection stays usable.
NEURA_TEST(host, sql_sqlite_memory_is_bounded) {
    SqliteFilePool pool("sql-heap-bound", false, 1'000'000);
    const auto lease = pool.acquire();
    std::string wide = "SELECT randomblob(900000)";
    for (int i = 1; i < 400; ++i) wide += ", randomblob(900000)";
    for (const std::string& statement :
         {wide, std::string("WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 1200) "
                            "SELECT randomblob(900000) FROM n ORDER BY 1")}) {
        const auto answer = pool.execute(lease, statement);
        expect_error(answer.completion, host_error::too_large, statement.substr(0, 60));
        check(answer.detail.find("memory") != std::string::npos, "names the reason: " + answer.detail);
    }
    check_equal(pool.number(lease, "SELECT 1"), std::int64_t{1}, "the connection is usable");
    pool.release(lease);
    check_equal(pool.open_connections(), std::size_t{1}, "and kept");
}

// The bound on SQLite's memory is the process's, set with sql.memory_bytes
// or --sql-memory-bytes: a statement above a small bound is TooLarge, and
// the next statement on the same pool and on another works.
NEURA_TEST(host, sql_sqlite_memory_bound_is_a_setting) {
    struct Restore {
        ~Restore() { sql::set_memory_bytes(sql::default_memory_bytes); }
    } restore;
    check_equal(sql::parse_memory_bytes("sql.memory_bytes", "8388608"), std::uint64_t{8'388'608}, "the least");
    for (const std::string text : {"8388607", "17179869185", "x", ""}) {
        bool refused = false;
        try {
            (void)sql::parse_memory_bytes("sql.memory_bytes", text);
        } catch (const std::exception&) {
            refused = true;
        }
        check(refused, "'" + text + "' is refused");
    }
    SqliteFilePool first("sql-heap-setting-a", false, 1'000'000);
    SqliteFilePool second("sql-heap-setting-b", false, 1'000'000);
    const auto one = first.acquire();
    const auto two = second.acquire();
    std::string wide = "SELECT randomblob(900000)";
    for (int i = 1; i < 24; ++i) wide += ", randomblob(900000)";
    check(first.execute(one, wide).completion.success, "21 MB under the default bound");
    {
        TemporaryDirectory directory("sql-heap-setting-local");
        sql::LocalSql local({"main=sqlite:" + (directory / "local.db")}, std::string("16777216"));
    }
    const auto answer = first.execute(one, wide);
    expect_error(answer.completion, host_error::too_large, "21 MB above a bound of 16 MiB");
    check(answer.detail.find("16777216 bytes for every pool together") != std::string::npos,
          "names the bound: " + answer.detail);
    check_equal(first.number(one, "SELECT 1"), std::int64_t{1}, "the same pool works next");
    check_equal(second.number(two, "SELECT 2"), std::int64_t{2}, "and another pool");
    first.release(one);
    second.release(two);
    check_equal(first.open_connections() + second.open_connections(), std::size_t{2}, "both connections are kept");
    bool refused = false;
    try {
        sql::LocalSql local({}, std::string("1024"));
    } catch (const std::exception& error) {
        refused = std::string(error.what()).find("--sql-memory-bytes") != std::string::npos;
    }
    check(refused, "--sql-memory-bytes below its range is refused by name");
}

// SQLite keeps temporary storage in memory (SQLITE_TEMP_STORE=3): a sort
// too large for the bound on SQLite's memory is TooLarge instead of spilling
// to a temporary file, and the same sort runs under a larger bound. A VFS
// in front of the default one counts the files SQLite opens without a name
// or as temporary storage: none. (Listing the temporary directory would see
// nothing either way: on Linux SQLite opens them unlinked.)
namespace {
sqlite3_vfs* counted_base = nullptr;
std::atomic<int> temporary_opens{0};
int counting_open(sqlite3_vfs*, const char* name, sqlite3_file* file, int flags, int* out) {
    constexpr int temporary = SQLITE_OPEN_TEMP_DB | SQLITE_OPEN_TEMP_JOURNAL | SQLITE_OPEN_TRANSIENT_DB |
                              SQLITE_OPEN_SUBJOURNAL;
    if (name == nullptr || (flags & temporary) != 0) ++temporary_opens;
    return counted_base->xOpen(counted_base, name, file, flags, out);
}
} // namespace

NEURA_TEST(host, sql_sqlite_sorts_stay_in_memory) {
    static sqlite3_vfs counting{};
    sql::set_memory_bytes(sql::default_memory_bytes); // starts SQLite
    counted_base = sqlite3_vfs_find(nullptr);
    counting = *counted_base;
    counting.zName = "neura-counting";
    counting.xOpen = counting_open;
    check(sqlite3_vfs_register(&counting, 1) == SQLITE_OK, "register the counting VFS");
    struct Restore {
        ~Restore() {
            sql::set_memory_bytes(sql::default_memory_bytes);
            sqlite3_vfs_unregister(&counting);
            sqlite3_vfs_register(counted_base, 1);
        }
    } restore;
    temporary_opens = 0;
    SqliteFilePool pool("sql-sort-memory", false, 1'000'000);
    const auto lease = pool.acquire();
    const std::string sort = "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 60) "
                             "SELECT randomblob(900000) AS b FROM n ORDER BY b";
    sql::set_memory_bytes(16u << 20);
    const auto refused = pool.execute(lease, sort);
    expect_error(refused.completion, host_error::too_large, "a 54 MB sort under a bound of 16 MiB");
    check(refused.detail.find("memory") != std::string::npos, "names the reason: " + refused.detail);
    sql::set_memory_bytes(sql::default_memory_bytes);
    check(pool.execute(lease, sort).completion.success, "the same sort under 256 MiB");
    const std::string small = "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 200000) "
                              "SELECT randomblob(100) AS b FROM n ORDER BY b";
    check(pool.execute(lease, small).completion.success, "a sort of 200,000 short rows");
    pool.release(lease);
    check_equal(temporary_opens.load(), 0, "no temporary file was opened");
    check_equal(pool.open_connections(), std::size_t{1}, "the connection is kept");
}

// Pragmas whose setting reaches past the connection are refused: the
// process's memory bounds, which other pools share, mmap_size, threads and
// temp_store. Reading them works. Functions and modules that reach files
// are not in the build.
NEURA_TEST(host, sql_sqlite_refuses_process_pragmas) {
    SqliteFilePool pool("sql-process-pragmas");
    SqliteFilePool other("sql-process-pragmas-other");
    const auto lease = pool.acquire();
    const auto before = pool.number(lease, "PRAGMA hard_heap_limit");
    for (const std::string statement :
         {"PRAGMA hard_heap_limit = 1", "PRAGMA hard_heap_limit(1)", "PRAGMA main.soft_heap_limit = 1",
          "PRAGMA hard_heap_limit = 0", "PRAGMA mmap_size = 1073741824", "PRAGMA threads = 8",
          "PRAGMA temp_store = FILE", "PRAGMA temp_store = 1"}) {
        pool.refused(lease, statement);
    }
    check_equal(pool.number(lease, "PRAGMA hard_heap_limit"), before, "the bound is unchanged");
    check(pool.number(lease, "PRAGMA soft_heap_limit") > 0, "the soft limit reads");
    check_equal(pool.number(lease, "PRAGMA temp_store"), std::int64_t{0}, "temp_store reads");
    for (const std::string statement :
         {"SELECT readfile('x')", "SELECT writefile('x', 'y')", "SELECT edit('x')", "SELECT fts3_tokenizer('simple')",
          "CREATE VIRTUAL TABLE v USING fts5(x)", "CREATE VIRTUAL TABLE v USING fts4(x)",
          "CREATE VIRTUAL TABLE v USING sqlite_dbpage", "SELECT * FROM sqlite_dbpage"}) {
        check(!pool.execute(lease, statement).completion.success, statement + " is not in the build");
    }
    pool.release(lease);
    check_equal(pool.open_connections(), std::size_t{1}, "refusals leave the connection in the pool");
    const auto next = other.acquire();
    check_equal(other.number(next, "SELECT 1"), std::int64_t{1}, "another pool works");
    other.release(next);
}

// A row larger than a page is refused before it is copied: a query fails
// with TooLarge, and a cursor skips the row and goes on.
NEURA_TEST(host, sql_sqlite_refuses_a_row_above_a_page) {
    SqliteFilePool pool("sql-row-bound");
    const auto lease = pool.acquire();
    const auto answer = pool.execute_query(lease, "SELECT randomblob(600000), randomblob(600000)");
    expect_error(answer.completion, host_error::too_large, "a row of 1.2 MB");
    check(answer.detail.find("one row holds more than 1000000 bytes") != std::string::npos,
          "refused as one row: " + answer.detail);
    // A cursor over a small row, a row above a page and a small row reads
    // the first, refuses the second, and goes on with the third.
    const auto cursor = pool.open_cursor(lease, "SELECT 1, zeroblob(1) UNION ALL SELECT 2, zeroblob(1200000) "
                                                "UNION ALL SELECT 3, zeroblob(1)");
    check(cursor.completion.success, "open the cursor: " + cursor.detail);
    const auto id = static_cast<std::int64_t>(cursor.completion.value.elements.at(0).bits);
    check(pool.fetch(id, 1).completion.success, "the first row");
    const auto big = pool.fetch(id, 1);
    expect_error(big.completion, host_error::too_large, "the row above a page");
    check(big.detail.find("a cursor skips the row") != std::string::npos, "skipped: " + big.detail);
    const auto third = pool.fetch(id, 10);
    check(third.completion.success, "the third row: " + third.detail);
    check_equal(third.completion.value.elements.at(0).bytes.size(), std::size_t{2}, "one row of two values");
    check_equal(third.completion.value.elements.back().bits, std::uint64_t{0}, "and no more rows");
    pool.release(lease);
}

// The bound on a statement's text applies to each statement of a script, so
// a migration of many short statements longer than the bound still runs, and
// a value stored before the bound was lowered is refused, not truncated.
NEURA_TEST(host, sql_sqlite_value_bound_keeps_scripts_and_refuses_stored_values) {
    TemporaryDirectory directory("sql-value-bound-script");
    const auto url = "main=sqlite:" + (directory / "stored.db");
    {
        const auto migrations = directory / "migrations";
        fs::create_directories(migrations);
        std::string script = "CREATE TABLE t (n INTEGER, b BLOB);\n";
        for (int i = 0; i < 2000; ++i) script += "INSERT INTO t (n) VALUES (" + std::to_string(i) + ");\n";
        check(script.size() > 2000, "the script is longer than the bound");
        std::ofstream(migrations + "/0001_create.sql") << script;
        sql::LocalSql local({url, "main.migrations=" + migrations, "main.max_value_bytes=2000"});
        auto* exchange = local.exchange();
        const auto lease = exchange->call(nvm::SqlOperation::Acquire, {text("main"), i64(0)});
        check(lease.completion.success, "acquire after the migration: " + lease.detail);
        (void)exchange->call(nvm::SqlOperation::Release, {lease.completion.value});
    }
    {
        sql::LocalSql local({url});
        auto* exchange = local.exchange();
        const auto lease = exchange->call(nvm::SqlOperation::Acquire, {text("main"), i64(0)});
        const auto stored = exchange->call(nvm::SqlOperation::Execute,
                                           {lease.completion.value, text("UPDATE t SET b = zeroblob(5000) WHERE n = 0"),
                                            HostValue{}, HostValue{}, HostValue{}, HostValue{}});
        check(stored.completion.success, "store 5,000 bytes under the default bound: " + stored.detail);
        (void)exchange->call(nvm::SqlOperation::Release, {lease.completion.value});
    }
    sql::LocalSql local({url, "main.max_value_bytes=1024"});
    auto* exchange = local.exchange();
    const auto lease = exchange->call(nvm::SqlOperation::Acquire, {text("main"), i64(0)});
    const auto call = [&](const std::string& statement) {
        return exchange->call(nvm::SqlOperation::Execute,
                              {lease.completion.value, text(statement), HostValue{}, HostValue{}, HostValue{}, HostValue{}});
    };
    expect_error(call("SELECT b FROM t WHERE n = 0").completion, host_error::too_large, "reading the stored value");
    check(call("SELECT count(*) FROM t WHERE n > 0").completion.success, "other rows are read");
    check(call("VACUUM").completion.success, "a vacuum copies the stored value whole");
    check(call("SELECT length(b) FROM t WHERE n = 0").completion.success, "its length is read without the value");
    check(call("DELETE FROM t WHERE n = 0").completion.success, "the row can be deleted");
    (void)exchange->call(nvm::SqlOperation::Release, {lease.completion.value});
    sql::LocalSql again({url});
    auto* other = again.exchange();
    const auto reread = other->call(nvm::SqlOperation::Acquire, {text("main"), i64(0)});
    check(other->call(nvm::SqlOperation::Execute, {reread.completion.value, text("SELECT count(*) FROM t"), HostValue{},
                                                   HostValue{}, HostValue{}, HostValue{}})
              .completion.success,
          "the database is intact after the vacuum");
    (void)other->call(nvm::SqlOperation::Release, {reread.completion.value});
}

// A program's own pool takes --sql-pool <name>.max_value_bytes from 1 to
// 64 MiB, from 1 KiB.
NEURA_TEST(host, sql_local_pool_value_bound_setting) {
    TemporaryDirectory directory("sql-local-bound");
    const auto url = "main=sqlite:" + (directory / "local.db");
    {
        sql::LocalSql local({url, "main.max_value_bytes=1024"});
        auto* exchange = local.exchange();
        const auto lease = exchange->call(nvm::SqlOperation::Acquire, {text("main"), i64(0)});
        check(lease.completion.success, "acquire");
        const auto answer = exchange->call(nvm::SqlOperation::Execute,
                                           {lease.completion.value, text("SELECT length(zeroblob(1025))"), HostValue{},
                                            HostValue{}, HostValue{}, HostValue{}});
        expect_error(answer.completion, host_error::too_large, "above the configured bound");
        (void)exchange->call(nvm::SqlOperation::Release, {lease.completion.value});
    }
    {
        sql::LocalSql local({url, "main.max_value_bytes=1024"});
        auto* exchange = local.exchange();
        const auto lease = exchange->call(nvm::SqlOperation::Acquire, {text("main"), i64(0)});
        check(lease.completion.success, "the least bound opens: " + lease.detail);
        expect_error(exchange->call(nvm::SqlOperation::Execute, {lease.completion.value, text("SELECT zeroblob(1025)"), HostValue{},
                                                                 HostValue{}, HostValue{}, HostValue{}})
                         .completion,
                     host_error::too_large, "one byte above the least bound");
        (void)exchange->call(nvm::SqlOperation::Release, {lease.completion.value});
    }
    for (const std::string setting : {"main.max_value_bytes=1023", "main.max_value_bytes=67108865",
                                      "main.max_value_bytes=x", "other.max_value_bytes=1024"}) {
        bool refused = false;
        try {
            sql::LocalSql local({url, setting});
        } catch (const std::exception&) {
            refused = true;
        }
        check(refused, setting + " is refused");
    }
}

// A sqlite::memory: pool has one connection, and its database lives as long
// as that connection: a statement that would leave session state is refused
// with Unsupported, naming the reason, and the data stays. Plain VACUUM works.
NEURA_TEST(host, sql_sqlite_memory_pool_keeps_its_database) {
    SqliteFilePool pool("sql-memory", true);
    auto lease = pool.acquire();
    pool.run(lease, "CREATE TABLE t(a)");
    pool.run(lease, "INSERT INTO t VALUES (1)");
    pool.release(lease);
    for (const std::string change : {"PRAGMA foreign_keys = OFF", "PRAGMA main.cache_size = 10",
                                     "CREATE TEMP TABLE scratch(a)", "CREATE TABLE temp.scratch(a)",
                                     "CREATE TEMP VIEW v AS SELECT 1",
                                     "CREATE TEMP TRIGGER spy AFTER INSERT ON main.t BEGIN SELECT 1; END"}) {
        lease = pool.acquire();
        const auto answer = pool.execute(lease, change);
        expect_error(answer.completion, host_error::unsupported, change);
        check(answer.detail.find("sqlite::memory:") != std::string::npos &&
                  answer.detail.find("session state") != std::string::npos,
              change + ": the detail names the reason: " + answer.detail);
        pool.release(lease);
        check_equal(pool.open_connections(), std::size_t{1}, change + ": the connection is kept");
        lease = pool.acquire();
        check_equal(pool.number(lease, "SELECT count(*) FROM t"), std::int64_t{1}, change + ": the data is there");
        check_equal(pool.number(lease, "PRAGMA foreign_keys"), std::int64_t{1}, change + ": foreign keys on");
        pool.release(lease);
    }
    // A lease released inside a transaction after its deadline has passed:
    // the transaction is rolled back and the connection kept.
    lease = pool.acquire();
    pool.begin(lease);
    pool.run(lease, "INSERT INTO t VALUES (2)");
    pool.set_deadline(sql::Clock::now() - std::chrono::seconds(1));
    pool.release(lease);
    pool.set_deadline(sql::Clock::time_point::max());
    check_equal(pool.open_connections(), std::size_t{1}, "a late release keeps the connection");
    lease = pool.acquire();
    check_equal(pool.number(lease, "SELECT count(*) FROM t"), std::int64_t{1}, "rolled back, and the data is there");
    pool.release(lease);
    lease = pool.acquire();
    pool.run(lease, "PRAGMA table_info(t)");
    pool.run(lease, "VACUUM");
    pool.refused(lease, "ATTACH '' AS x");
    pool.release(lease);
    lease = pool.acquire();
    check_equal(pool.number(lease, "SELECT count(*) FROM t"), std::int64_t{1}, "VACUUM kept the data");
    pool.release(lease);
    check_equal(pool.open_connections(), std::size_t{1}, "one connection throughout");
}
#endif

// The TCP services check the kind of the socket they are given: a stream
// service takes a TCP, Unix stream or sequenced-packet stream, accept a
// listener. Any other ID is invalid_input, in the immediate and the pending
// forms. close is shared by every kind.
NEURA_TEST(host, tcp_services_check_the_kind_of_the_socket) {
    Host host(everything());
    const auto [listener, client, server] = connected(host);
    const auto udp = host.call("neura.net.udp.bind", {text("127.0.0.1"), i32(0)});
    expect_ok(udp, "udp bind");
    TemporaryDirectory directory("kinds");
    const auto datagram = host.call("neura.net.unix.datagram", {text((directory.path() / "d.sock").string())});
    expect_ok(datagram, "unix datagram");
    const auto unix_path = (directory.path() / "s.sock").string();
    const auto unix_listener = host.call("neura.net.unix.listen", {text(unix_path)});
    const auto unix_client = host.call("neura.net.unix.connect", {text(unix_path)});
    expect_ok(unix_client, "unix connect");
    const auto closed = host.call("neura.net.connect", {text("127.0.0.1"),
                                                        host.call("neura.net.local_port", {i64(listener)}).value,
                                                        i64(2'000'000'000)});
    expect_ok(closed, "a connection to close");
    expect_ok(host.call("neura.net.close", {closed.value}), "close it");

    std::vector<std::pair<std::string, HostValue>> not_streams = {
        {"a UDP socket", udp.value},     {"a Unix datagram socket", datagram.value},
        {"a TCP listener", i64(listener)}, {"a Unix listener", unix_listener.value},
        {"a closed ID", closed.value},   {"an unknown ID", i64(999'999)},
    };
#ifdef __linux__
    const auto pipe = host.call("neura.net.pipe", {});
    expect_ok(pipe, "pipe");
    not_streams.emplace_back("a pipe's read end", pipe.value.elements.at(0));
    not_streams.emplace_back("a pipe's write end", pipe.value.elements.at(1));
#endif
    auto* pending_read = host.registry.find("neura.net.read", 2);
    auto* pending_write = host.registry.find("neura.net.write", 3);
    auto* pending_accept = host.registry.find("neura.net.accept", 3);
    check(pending_read && pending_read->overlapping() && pending_write && pending_write->overlapping() &&
              pending_accept && pending_accept->overlapping(),
          "read 2, write 3 and accept 3 have pending forms");
    const auto refused_at_start = [&](auto* service, const std::vector<HostValue>& arguments,
                                      const std::string& what) {
        auto started = service->begin(nvm::HostRequest{0, 0, arguments});
        const auto* done = std::get_if<HostCompletion>(&started);
        check(done != nullptr, what + " answers at once");
        if (done) expect_error(*done, host_error::invalid_input, what);
    };
    for (const auto& [kind, id] : not_streams) {
        expect_error(host.call("neura.net.read", {id, i32(8), i64(1'000'000)}), host_error::invalid_input,
                     "read of " + kind);
        expect_error(host.call("neura.net.write", {id, bytes("x")}), host_error::invalid_input, "write to " + kind);
        refused_at_start(pending_read, {id, i32(8), i64(0)}, "pending read of " + kind);
        refused_at_start(pending_write, {id, bytes("x")}, "pending write to " + kind);
    }
    for (const auto& [kind, id] : std::vector<std::pair<std::string, HostValue>>{
             {"a TCP stream", i64(server)}, {"a UDP socket", udp.value}, {"a Unix datagram socket", datagram.value},
             {"a Unix stream", unix_client.value}, {"a closed ID", closed.value}, {"an unknown ID", i64(999'999)}}) {
        expect_error(host.call("neura.net.accept", {id}), host_error::invalid_input, "accept on " + kind);
        refused_at_start(pending_accept, {id}, "pending accept on " + kind);
    }
#ifdef __linux__
    expect_error(host.call("neura.net.local_port", {pipe.value.elements.at(0)}), host_error::invalid_input,
                 "the port of a pipe end");
#endif
    // The kinds the library drives through them still work: a Unix stream
    // reads and writes, and close takes every kind.
    const auto unix_server = host.call("neura.net.accept", {unix_listener.value});
    expect_ok(unix_server, "unix accept");
    check_equal(as_i32(host.call("neura.net.write", {unix_client.value, bytes("unix")}).value), 4, "unix write");
    check_equal(host.call("neura.net.read", {unix_server.value, i32(8), i64(2'000'000'000)}).value.bytes,
                std::string("unix"), "unix read");
    expect_ok(host.call("neura.net.local_port", {udp.value}), "the port of a UDP socket");
    expect_ok(host.call("neura.net.close", {udp.value}), "close a UDP socket");
    expect_ok(host.call("neura.net.close", {datagram.value}), "close a Unix datagram socket");
#ifdef __linux__
    expect_ok(host.call("neura.net.close", {pipe.value.elements.at(0)}), "close a pipe end");
#endif
    expect_error(host.call("neura.net.close", {closed.value}), host_error::invalid_input, "close a closed ID");
    expect_error(host.call("neura.net.close", {i64(999'999)}), host_error::invalid_input, "close an unknown ID");
}

NEURA_TEST(host, socket_extensions_reject_bad_requests) {
    Host host(everything());
    Host denied({});
    expect_error(host.call("neura.net.local_address", {i64(0)}), host_error::invalid_input, "unknown socket address");
    expect_error(host.call("neura.net.shutdown", {i64(0), i32(3)}), host_error::invalid_input, "invalid shutdown");
    expect_error(host.call("neura.net.raw.open", {i32(0), i32(256)}), host_error::invalid_input, "invalid raw family");
    expect_error(host.call("neura.net.raw.send_to", {i64(0), text("127.0.0.1"), bytes("data")}),
                 host_error::invalid_input, "send requires a raw socket ID");
    expect_error(host.call("neura.net.raw.receive_from", {i64(0), i32(1), i64(0)}),
                 host_error::invalid_input, "receive requires a raw socket ID");
    expect_error(host.call("neura.net.mptcp.connect", {text("127.0.0.1"), i32(0), i64(-1)}),
                 host_error::invalid_input, "negative connect timeout");
    expect_error(host.call("neura.net.mptcp.listen", {text("127.0.0.1"), i32(-1)}),
                 host_error::invalid_input, "invalid listen port");
    expect_error(host.call("neura.net.splice", {i64(0), i64(0), i64(1)}, 2),
                 host_error::invalid_input, "relay requires two connected streams");
    expect_error(host.call("neura.net.send_zerocopy", {i64(0), bytes("data")}),
                 host_error::invalid_input, "send requires a stream socket ID");
    expect_error(host.call("neura.net.udp.send_segmented", {i64(0), text("127.0.0.1"), i32(1), bytes("data"), i32(0)}),
                 host_error::invalid_input, "invalid segment size");
    expect_error(host.call("neura.net.udp.receive_segments", {i64(0), i32(1), i64(0)}),
                 host_error::invalid_input, "coalesced receive requires UDP");
    expect_error(host.call("neura.runtime.event_loop", {i32(0)}), host_error::invalid_input, "invalid wait backend");
    expect_error(denied.call("neura.runtime.event_loop", {i32(4)}), host_error::capability_denied, "wait backend denied");

    HostValue option;
    option.elements.push_back(i32(1));
    expect_error(host.call("neura.net.listen", {text("127.0.0.1"), i32(0), option, HostValue{}}, 3),
                 host_error::invalid_input, "parallel listen option lists");
    expect_error(host.call("neura.net.udp.bind", {text("127.0.0.1"), i32(0), option, HostValue{}}, 2),
                 host_error::invalid_input, "parallel UDP option lists");
}

NEURA_TEST(host, mdns_loopback_exchange_collects_only_matching_multicast) {
    // A test-only querier and responder on the IPv4 loopback multicast group.
    struct Socket {
        int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
        ~Socket() { ::close(fd); }
    } peer, other_port;
    check(peer.fd >= 0 && other_port.fd >= 0, "open mDNS senders");
    const int enabled = 1;
    check(::setsockopt(peer.fd, SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof enabled) == 0, "share mDNS port");
#ifdef SO_REUSEPORT
    check(::setsockopt(peer.fd, SOL_SOCKET, SO_REUSEPORT, &enabled, sizeof enabled) == 0, "share mDNS group");
#endif
    sockaddr_in group{};
    group.sin_family = AF_INET;
    group.sin_port = htons(5353);
    check(::inet_pton(AF_INET, "224.0.0.251", &group.sin_addr) == 1, "mDNS IPv4 group");
    // Only the querier's wildcard socket should receive unicast to this port.
    check(::bind(peer.fd, reinterpret_cast<sockaddr*>(&group), sizeof group) == 0, "bind mDNS group and port");
    const ip_mreq membership{group.sin_addr, in_addr{htonl(INADDR_LOOPBACK)}};
    check(::setsockopt(peer.fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &membership, sizeof membership) == 0, "join group");
    check(::setsockopt(peer.fd, IPPROTO_IP, IP_MULTICAST_IF, &membership.imr_interface,
                       sizeof membership.imr_interface) == 0, "send via loopback");
    check(::setsockopt(other_port.fd, IPPROTO_IP, IP_MULTICAST_IF, &membership.imr_interface,
                       sizeof membership.imr_interface) == 0, "send noise via loopback");
    sockaddr_in unicast = group;
    unicast.sin_addr = membership.imr_interface;
    sockaddr_in ephemeral = unicast;
    ephemeral.sin_port = 0;
    check(::bind(other_port.fd, reinterpret_cast<sockaddr*>(&ephemeral), sizeof ephemeral) == 0,
          "bind a different source port");
    const unsigned char ttl = 255;
    check(::setsockopt(peer.fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl) == 0, "mDNS outbound TTL");
#ifndef __APPLE__
    // The responder sends from its group-bound socket, so the querier's
    // wildcard socket is the only one here that a unicast to port 5353 reaches.
    const int responder_fd = peer.fd;
#else
    // macOS refuses to send from a socket bound to a multicast address
    // (EADDRNOTAVAIL), so the response comes from a second port-5353 socket
    // that has not joined the group and so does not receive the query.
    Socket sender;
    check(::setsockopt(sender.fd, SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof enabled) == 0, "share sender port");
#ifdef SO_REUSEPORT
    check(::setsockopt(sender.fd, SOL_SOCKET, SO_REUSEPORT, &enabled, sizeof enabled) == 0, "share sender port");
#endif
    sockaddr_in wildcard = group;
    wildcard.sin_addr.s_addr = htonl(INADDR_ANY);
    check(::bind(sender.fd, reinterpret_cast<sockaddr*>(&wildcard), sizeof wildcard) == 0, "bind mDNS sender");
    check(::setsockopt(sender.fd, IPPROTO_IP, IP_MULTICAST_IF, &membership.imr_interface,
                       sizeof membership.imr_interface) == 0, "send responses via loopback");
    check(::setsockopt(sender.fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl) == 0, "response TTL");
    const int responder_fd = sender.fd;
#endif
    const std::string query("\0\0\0\0\0\1\0\0\0\0\0\0\x04h3md\x05local\0\0\1\0\1", 28);
    auto response = query;
    response[2] = static_cast<char>(0x84);
    auto wrong_port = response;
    wrong_port[3] = 1;
    auto wrong_destination = response;
    wrong_destination[3] = 2;
    const auto send = [](int descriptor, const std::string& message, const sockaddr_in& destination) {
        const auto sent = ::sendto(descriptor, message.data(), message.size(), 0,
                                   reinterpret_cast<const sockaddr*>(&destination), sizeof destination);
        return sent >= 0 && static_cast<std::size_t>(sent) == message.size();
    };
    std::array<bool, 3> sent{};
    std::jthread responder([&](std::stop_token stop) {
        while (!stop.stop_requested()) {
            pollfd readable{peer.fd, POLLIN, 0};
            if (::poll(&readable, 1, 10) != 1) continue;
            std::array<char, 128> data{};
            const auto size = ::recv(peer.fd, data.data(), data.size(), MSG_DONTWAIT);
            if (size < 0 || std::string_view(data.data(), static_cast<std::size_t>(size)) != query) continue;
            sent[0] = send(other_port.fd, wrong_port, group);
#ifndef __APPLE__
            sent[1] = send(responder_fd, wrong_destination, unicast);
#else
            sent[1] = true; // The same-port unicast is not sent on macOS; see below.
#endif
            sent[2] = send(responder_fd, response, group);
            return;
        }
    });
    Host host(everything());
    const auto answer = host.call("neura.net.mdns.exchange", {bytes(query), i64(150'000'000), text("127.0.0.1")});
    responder.request_stop();
    responder.join();
    expect_ok(answer, "mDNS query");
    check(sent[0] && sent[1] && sent[2], "the three loopback datagrams were sent");
    const auto contains = [&](const std::string& message) {
        return std::any_of(answer.value.elements.begin(), answer.value.elements.end(),
                           [&](const auto& packet) { return packet.bytes == message; });
    };
    check(contains(response), "received the loopback responder's exact datagram");
    check(!contains(wrong_port), "multicast from a non-mDNS source port was discarded");
#ifndef __APPLE__
    check(!contains(wrong_destination), "same-port unicast was discarded");
#else
    // Not checked on macOS. The system's mDNSResponder holds *:5353 with
    // SO_REUSEPORT, as does the sender above, and a unicast is delivered to
    // only one of them, so the datagram might never reach the querier and
    // the check could pass without testing the querier's filter.
#endif
    for (const auto window : {std::int64_t{-1}, std::int64_t{0}, std::int64_t{5'000'000'001}, INT64_MAX}) {
        expect_error(host.call("neura.net.mdns.exchange", {bytes(query), i64(window), text("127.0.0.1")}),
                     host_error::invalid_input, "mDNS window must be positive and at most five seconds");
    }
    Host denied({});
    expect_error(denied.call("neura.net.mdns.exchange", {bytes(query), i64(1), text("127.0.0.1")}),
                 host_error::capability_denied, "mDNS denied");
}

NEURA_TEST(host, socket_options_resolution_and_send_file) {
    Host host(everything());
    const auto [listener, client, server] = connected(host);
    const auto set = [&](std::int64_t socket, std::int32_t option, std::int64_t value) {
        return host.call("neura.net.option.set", {i64(socket), i32(option), i64(value)});
    };
    const auto get = [&](std::int64_t socket, std::int32_t option) {
        return host.call("neura.net.option.get", {i64(socket), i32(option)});
    };
    expect_ok(set(client, 3, 1), "TCP_NODELAY");
    check(as_i64(get(client, 3).value) != 0, "TCP_NODELAY reads back");
    expect_ok(set(client, 6, 1), "SO_KEEPALIVE");
    check(as_i64(get(client, 6).value) != 0, "SO_KEEPALIVE reads back");
    expect_ok(set(listener, 1, 1), "SO_REUSEADDR");
#ifdef __linux__
    expect_ok(set(client, 5, 1500), "TCP_USER_TIMEOUT");
    check_equal(as_i64(get(client, 5).value), std::int64_t{1500}, "TCP_USER_TIMEOUT reads back");
    expect_ok(set(client, 7, 30), "TCP_KEEPIDLE");
    expect_ok(set(client, 8, 5), "TCP_KEEPINTVL");
    expect_ok(set(client, 9, 4), "TCP_KEEPCNT");
    check_equal(as_i64(get(client, 9).value), std::int64_t{4}, "TCP_KEEPCNT reads back");
    expect_ok(set(listener, 2, 1), "SO_REUSEPORT");
    expect_ok(set(listener, 4, 16), "TCP_FASTOPEN");
#endif
    expect_error(set(client, 99, 1), host_error::invalid_input, "unknown option");
    expect_error(set(client, 3, -1), host_error::invalid_input, "negative value");
    expect_error(set(1234, 3, 1), host_error::invalid_input, "unknown socket");

    const auto local = host.call("neura.net.resolve", {text("localhost"), i32(4)});
    expect_ok(local, "resolve localhost");
    check(!local.value.elements.empty() && local.value.elements[0].bytes == "127.0.0.1", "localhost is 127.0.0.1");
    const auto numeric = host.call("neura.net.resolve", {text("::1"), i32(0)});
    expect_ok(numeric, "resolve a numeric address");
    check_equal(numeric.value.elements.at(0).bytes, std::string("::1"), "numeric address");
    // NotFound with a working resolver; Other when the machine has none.
    const auto invalid = host.call("neura.net.resolve", {text("name.invalid"), i32(0)});
    check(!invalid.success && (invalid.value.bits == host_error::not_found || invalid.value.bits == host_error::other),
          "the .invalid domain does not resolve");
    expect_error(host.call("neura.net.resolve", {text("localhost"), i32(5)}), host_error::invalid_input, "family");

    TemporaryDirectory directory("send-file");
    const auto file_path = directory.path() / "payload";
    {
        std::ofstream out(file_path, std::ios::binary);
        out << "0123456789abcdef";
    }
    const auto file = host.call("neura.fs.open", {text(file_path.string()), i32(0)});
    expect_ok(file, "open the payload");
    const auto sent = host.call("neura.net.send_file", {i64(server), file.value, i64(4), i64(8)});
    expect_ok(sent, "send_file");
    check_equal(as_i64(sent.value), std::int64_t{8}, "send_file count");
    check_equal(host.call("neura.net.read", {i64(client), i32(64), i64(2'000'000'000)}).value.bytes,
                std::string("456789ab"), "send_file bytes");
    const auto past_end = host.call("neura.net.send_file", {i64(server), file.value, i64(12), i64(100)});
    check_equal(as_i64(past_end.value), std::int64_t{4}, "send_file stops at the end of the file");
    expect_error(host.call("neura.net.send_file", {i64(listener), file.value, i64(0), i64(1)}),
                 host_error::invalid_input, "send_file to a listener");

    nvm::Capabilities net_only;
    net_only.net = true;
    Host no_files(net_only);
    expect_error(no_files.call("neura.net.send_file", {i64(1), i64(1), i64(0), i64(1)}),
                 host_error::capability_denied, "send_file needs fs");
    Host nothing({});
    for (const auto* name : {"neura.net.udp.bind", "neura.net.unix.listen", "neura.net.unix.connect",
                             "neura.net.unix.datagram", "neura.net.resolve"}) {
        const bool udp = std::string_view(name) == "neura.net.udp.bind";
        const bool resolve = std::string_view(name) == "neura.net.resolve";
        std::vector<HostValue> arguments{text("127.0.0.1")};
        if (udp || resolve) arguments.push_back(i32(0));
        expect_error(nothing.call(name, std::move(arguments)), host_error::capability_denied, name);
    }
    expect_error(nothing.call("neura.net.option.set", {i64(1), i32(3), i64(1)}), host_error::capability_denied,
                 "option denied");
}

// OpenSSL's repeated write-retry answer cannot be induced through the
// provider, which drains its BIO on every call; check the schedule itself.
NEURA_TEST(host, dtls_write_retry_waits_on_the_socket) {
    using nvm::dtls_internal::write_retry_wait;
    constexpr std::int64_t ms = 1'000'000;
    check_equal(write_retry_wait(0, true, 30'000 * ms), std::int64_t{0}, "first retry after a drain is immediate");
    check_equal(write_retry_wait(0, false, 30'000 * ms), ms, "a retry without drained output waits");
    check_equal(write_retry_wait(1, true, 30'000 * ms), 2 * ms, "a repeated retry waits even after a drain");
    check_equal(write_retry_wait(3, false, 30'000 * ms), 8 * ms, "the wait doubles");
    check_equal(write_retry_wait(6, false, 30'000 * ms), 64 * ms, "the wait reaches 64 ms");
    check_equal(write_retry_wait(999, false, 30'000 * ms), 64 * ms, "and stays there");
    check_equal(write_retry_wait(5, false, 3 * ms), 3 * ms, "the protocol timer or deadline caps the wait");
    check_equal(write_retry_wait(5, false, 1), std::int64_t{1}, "a nearly expired deadline is still a wait");
    for (int retries = 1; retries < 50; ++retries) {
        check(write_retry_wait(retries, true, 30'000 * ms) > 0, "only the first drained retry is immediate");
    }
}

NEURA_TEST(host, entropy_comes_from_the_system_generator) {
    Host host(everything());
    const auto first = host.call("neura.entropy.fill", {i32(32)});
    const auto second = host.call("neura.entropy.fill", {i32(32)});
    expect_ok(first, "entropy");
    check_equal(first.value.bytes.size(), std::size_t{32}, "entropy length");
    check(first.value.bytes != second.value.bytes, "two draws differ");
    check_equal(host.call("neura.entropy.fill", {i32(0)}).value.bytes.size(), std::size_t{0}, "empty draw");
    expect_error(host.call("neura.entropy.fill", {i32(-1)}), host_error::invalid_input, "negative count");
    expect_error(host.call("neura.entropy.fill", {i32((1 << 20) + 1)}), host_error::invalid_input, "over 1 MiB");

    const auto hardware = host.call("neura.entropy.hardware", {i32(20)});
    if (hardware.success) {
        check_equal(hardware.value.bytes.size(), std::size_t{20}, "hardware entropy length");
        check(hardware.value.bytes != host.call("neura.entropy.hardware", {i32(20)}).value.bytes, "two hardware draws");
    } else {
        check_equal(static_cast<std::uint32_t>(hardware.value.bits), host_error::unsupported, "no hardware source");
    }
    expect_error(host.call("neura.entropy.hardware", {i32(-1)}), host_error::invalid_input, "negative hardware count");
    const auto generation = host.call("neura.process.generation", {});
    expect_ok(generation, "generation");
    check_equal(host.call("neura.process.generation", {}).value.bits, generation.value.bits, "stable without a fork");
    const pid_t child = ::fork();
    if (child == 0) {
        const auto forked = host.call("neura.process.generation", {});
        std::_Exit(forked.value.bits == generation.value.bits + 1 ? 0 : 1);
    }
    int status = 0;
    ::waitpid(child, &status, 0);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "a forked child sees the next generation");
    check_equal(host.call("neura.process.generation", {}).value.bits, generation.value.bits,
                "forking does not change the parent's generation");
#if defined(__linux__) && defined(SYS_fork)
    // Bypass libc's atfork callbacks: PID fallback must still change the token.
    const auto raw_child = static_cast<pid_t>(::syscall(SYS_fork));
    check(raw_child >= 0, "syscall fork succeeds");
    if (raw_child == 0) {
        const auto forked = host.call("neura.process.generation", {});
        std::_Exit(forked.success && forked.value.bits == generation.value.bits + 1 ? 0 : 1);
    }
    ::waitpid(raw_child, &status, 0);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "PID fallback detects a fork without atfork");
#endif
    Host nothing({});
    expect_error(nothing.call("neura.entropy.hardware", {i32(1)}), host_error::capability_denied, "hardware denied");
    expect_error(nothing.call("neura.process.generation", {}), host_error::capability_denied, "generation denied");
}


NEURA_TEST(host, generation_snapshot_abi_and_uevents) {
    namespace generation = nvm::generation_internal;
    std::array<unsigned char, generation::vmclock_size> bytes{};
    const auto put = [&](std::size_t offset, std::uint64_t value, std::size_t width) {
        for (std::size_t i = 0; i < width; ++i) bytes[offset + i] = static_cast<unsigned char>(value >> (8 * i));
    };
    check(!generation::vmclock_generation(bytes).valid, "reject an invalid device ABI");
    put(0, 0x4b4c4356, 4);
    put(4, bytes.size(), 4);
    put(8, 1, 2);
    auto observed = generation::vmclock_generation(bytes);
    check(observed.valid && !observed.generation, "old device with no generation field is usable");
    put(24, 1u << 8, 8);
    put(104, 0x0123456789abcdef, 8);
    observed = generation::vmclock_generation(bytes);
    check(observed.valid && observed.generation == 0x0123456789abcdef, "decode the little-endian generation");
    check(!generation::vmclock_generation(std::span(bytes).first(104)).valid, "reject a truncated counter");
    put(4, 104, 4);
    check(!generation::vmclock_generation(bytes).valid, "reject a counter outside the declared device size");
    using namespace std::string_view_literals;
    check(generation::vmgenid_event("change@/devices/vmgenid\0NEW_VMGENID=1\0"sv), "generation event");
    check(!generation::vmgenid_event("OTHER_NEW_VMGENID=1\0"sv), "reject a substring field");
    check(!generation::vmgenid_event("NEW_VMGENID=10\0"sv), "reject another field value");
}

NEURA_TEST(host, library_drbg_reseeds_after_generation_change) {
    const auto image = build_with_library(environment, environment.source_dir / "tests/backend/host/drbg-generation.nra");
    for (const bool fail_reseed : {false, true}) {
        std::size_t observations = 0;
        std::size_t draws = 0;
        nvm::HostRegistry registry;
        nvm::FunctionService generation(
            {"neura.process.generation", 1, {}, {nvr::TypeKind::Unsigned, 64}, {nvr::TypeKind::Unsigned, 32}},
            [&](const nvm::HostRequest&) {
                return HostCompletion::ok(i64(++observations < 3 ? 7 : 8));
            });
        nvm::HostType byte_list{nvr::TypeKind::List};
        byte_list.components.push_back({nvr::TypeKind::Unsigned, 8});
        nvm::FunctionService entropy(
            {"neura.entropy.fill", 1, {{nvr::TypeKind::Signed, 32}}, byte_list, {nvr::TypeKind::Unsigned, 32}},
            [&](const nvm::HostRequest& request) {
                ++draws;
                check_equal(as_i32(request.arguments.at(0)), 32, "DRBG seed request size");
                if (fail_reseed && draws == 2) return HostCompletion::failed(i32(host_error::other));
                check(draws <= 2, "unchanged generation must not reseed");
                return HostCompletion::ok(bytes(std::string(32, draws == 1 ? '\x11' : '\x22')));
            });
        registry.add(generation);
        registry.add(entropy);
        const auto result = nvm::run(image, nvm::bind(image, registry), {});
        check_equal(draws, std::size_t{2}, "generation change reaches OS reseed");
        if (fail_reseed) {
            check(!result.completed && result.trap.kind == nvm::TrapKind::Program, "failed reseed traps before output");
            check(result.trap.detail.find("reseed after fork failed") != std::string::npos,
                  "the trap identifies the failed generation-change reseed");
            check_equal(observations, std::size_t{3}, "failure occurs on generation change");
        } else {
            check(result.completed && result.status == 0, "reseed stream matches explicit reference");
            check_equal(observations, std::size_t{4}, "every output checks the generation");
        }
    }
}

// Secret memory (src/nvm/secret_services.cpp): locked, dump-excluded pages
// addressed by handle, zeroed on release.
NEURA_TEST(secret_memory, secret_memory_is_locked_and_released) {
    nvm::SecretServices secrets(true);
    nvm::HostRegistry registry;
    secrets.register_all(registry);
    const auto call = [&](std::string_view name, std::vector<HostValue> arguments) {
        return registry.find(name, 1)->invoke(nvm::HostRequest{0, 0, std::move(arguments)});
    };
#ifdef __linux__
    const auto created = call("neura.memory.lock.create", {i32(32)});
    expect_ok(created, "create");
    const auto handle = created.value;
    check_equal(secrets.live_buffers(), std::size_t{1}, "one buffer");
    expect_ok(call("neura.memory.lock.write", {handle, i32(0), bytes("correct horse battery staple")}), "write");
    const auto read = call("neura.memory.lock.read", {handle, i32(8), i32(5)});
    expect_ok(read, "read");
    check_equal(read.value.bytes, std::string("horse"), "read back");
    const auto zeroes = call("neura.memory.lock.read", {handle, i32(28), i32(4)});
    check_equal(zeroes.value.bytes, std::string(4, '\0'), "the rest is zero-filled");
    std::string whole = "correct horse battery staple";
    whole.append(4, '\0');
    check(call("neura.memory.lock.equal", {handle, bytes(whole)}).value.bits == 1, "equal");
    check(call("neura.memory.lock.equal", {handle, bytes("correct horse")}).value.bits == 0, "shorter is not equal");
    whole[0] = 'C';
    check(call("neura.memory.lock.equal", {handle, bytes(whole)}).value.bits == 0, "one byte differs");
    expect_error(call("neura.memory.lock.write", {handle, i32(30), bytes("xyz")}), host_error::invalid_input,
                 "write past the end");
    expect_error(call("neura.memory.lock.read", {handle, i32(-1), i32(1)}), host_error::invalid_input, "offset -1");
    expect_error(call("neura.memory.lock.read", {i64(99), i32(0), i32(1)}), host_error::invalid_input, "forged handle");
    expect_error(call("neura.memory.lock.create", {i32(0)}), host_error::invalid_input, "size 0");
    expect_error(call("neura.memory.lock.create", {i32(65537)}), host_error::invalid_input, "size past 64 KiB");

    // The kernel's view of the mapping: locked and excluded from core dumps.
    // AddressSanitizer intercepts mlock and makes it do nothing, so a
    // sanitized build has no locked mapping to find.
#if defined(__SANITIZE_ADDRESS__)
#define NEURA_TEST_MLOCK_INTERCEPTED 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define NEURA_TEST_MLOCK_INTERCEPTED 1
#endif
#endif
#if !defined(NEURA_TEST_MLOCK_INTERCEPTED)
    std::ifstream smaps("/proc/self/smaps");
    std::string line;
    bool in_region = false;
    bool locked = false;
    bool dont_dump = false;
    bool wipe_on_fork = false;
    while (std::getline(smaps, line)) {
        if (!line.empty() && std::isxdigit(static_cast<unsigned char>(line[0])) && line.find('-') != std::string::npos) {
            in_region = false;
            continue;
        }
        if (line.starts_with("Locked:") && line.find(" 4 kB") != std::string::npos) in_region = true;
        if (line.starts_with("Locked:") && line.find(" 0 kB") == std::string::npos) locked = true;
        if (in_region && line.starts_with("VmFlags:")) {
            dont_dump = dont_dump || line.find(" dd") != std::string::npos;
            wipe_on_fork = wipe_on_fork || line.find(" wf") != std::string::npos;
        }
    }
    check(locked, "a mapping is locked");
    check(dont_dump, "the locked mapping is excluded from core dumps (dd)");
    check(wipe_on_fork, "the locked mapping is wiped in a forked child (wf)");
#endif

    expect_ok(call("neura.memory.lock.release", {handle}), "release");
    check_equal(secrets.live_buffers(), std::size_t{0}, "released");
    expect_error(call("neura.memory.lock.read", {handle, i32(0), i32(1)}), host_error::invalid_input, "stale handle");
    expect_error(call("neura.memory.lock.release", {handle}), host_error::invalid_input, "second release");

    // The 1 MiB budget, then release_all at the end of the run.
    std::size_t made = 0;
    for (; made < 40; ++made) {
        if (!call("neura.memory.lock.create", {i32(65536)}).success) break;
    }
    check(made == 16, "sixteen 64 KiB buffers fit the 1 MiB budget: " + std::to_string(made));
    expect_error(call("neura.memory.lock.create", {i32(1)}), host_error::too_large, "past the budget");
    secrets.release_all();
    check_equal(secrets.locked_bytes(), std::size_t{0}, "nothing locked after release_all");

    secrets.set_recording(true);
    expect_error(call("neura.memory.lock.create", {i32(16)}), host_error::unsupported, "no buffer in a recorded run");
#else
    (void)call;
#endif
    nvm::SecretServices denied(false);
    nvm::HostRegistry other;
    denied.register_all(other);
    expect_error(other.find("neura.memory.lock.create", 1)->invoke(nvm::HostRequest{0, 0, {i32(8)}}),
                 host_error::capability_denied, "secret memory without the entropy group");
}


#if defined(NEURA_HAS_SQL) && !defined(__EMSCRIPTEN__)
// Exercise the production cookie and the host's independent authority
// checks even on builds without a TLS transport.
NEURA_TEST(host, endpoint_session_secure_cookie_and_request_binding) {
    using Sessions = server::SessionHost;
    const Sessions::Config config{{"sessions.origin", "https://app.example"}};
    Sessions sessions(config, {});
    nvm::ServerRequest request;
    request.method = "POST";
    request.peer = "192.0.2.1";
    request.scheme = "https";
    request.headers = {{"host", "app.example"}, {"origin", "https://app.example"}, {"neura-version", "1"}};
    // Worker Call 7, operation 4, login policy staff, identity user.
    const std::vector<std::uint8_t> login{7, 0, 0, 0, 4, 0, 0, 0, 2, 0, 0, 0, 5, 0, 0, 0,
                                         's', 't', 'a', 'f', 'f', 'u', 's', 'e', 'r'};
    const std::vector<std::uint8_t> ok{7, 0, 0, 0, 0, 0, 0, 0};
    Sessions::Request issue(sessions, request);
    check(issue.answer(std::span(login).first(15))[4] == host_error::invalid_input, "short session call");
    check(issue.answer(login) == ok, "login staged");
    check(issue.answer(login)[4] == host_error::invalid_input, "only one staged mutation");
    nvm::HeaderPairs fields{{"Cache-Control", "public, max-age=600"}};
    check(issue.finish(200, fields) == 0, "successful reply");
    check(issue.answer(login)[4] == host_error::invalid_input, "session closed after response head");
    std::string cookie;
    for (const auto& [key, value] : fields) {
        if (key == "Set-Cookie") cookie = value;
        if (key == "Cache-Control") check(value == "private, no-store", "session responses cannot be cached");
    }
    check(cookie.starts_with("__Host-neura_session=") && cookie.ends_with("; Secure") &&
          cookie.find("; Path=/; HttpOnly; SameSite=Strict; Max-Age=1800") != cookie.npos,
          "host-only secure session cookie");
    request.headers.emplace_back("cookie", cookie.substr(0, cookie.find(';')));
    request.headers.emplace_back("cookie", "theme=light");
    const auto assignment = sessions.assignment(request);
    check(assignment.headers.size() == 4 && assignment.headers.back().second == "theme=light",
          "only the application cookie reaches the worker");
    auto validate = login;
    validate[8] = 1;
    validate.resize(validate.size() - 4);
    auto principal = ok;
    principal.insert(principal.end(), {'u', 's', 'e', 'r'});
    check(Sessions::Request(sessions, request).answer(validate) == principal, "assigned principal");
    request.scheme = "http";
    check(Sessions::Request(sessions, request).answer(validate)[4] == host_error::permission_denied,
          "a secure cookie cannot authorize an HTTP request");
}
#endif

// A request field or configuration value that is not UTF-8 cannot reach
// the program as text: the provider answers InvalidInput, and the program's
// `serve` fails, instead of trapping on the completion. The host refuses
// such a field with 400 first; this is the worker side of that rule.
NEURA_TEST(host, application_services_refuse_text_that_is_not_utf8) {
    struct Exchange final : nvm::ServerExchange {
        explicit Exchange(nvm::ServerRequest given) : request(std::move(given)) {}
        std::optional<nvm::ServerRequest> next() override { return request; }
        std::uint32_t read_body(std::size_t, std::string& out) override {
            out.clear();
            return 0;
        }
        std::uint32_t respond(std::uint32_t, const nvm::HeaderPairs&, std::string_view, bool) override { return 0; }
        std::uint32_t write_body(std::string_view) override { return 0; }
        std::uint32_t close_body() override { return 0; }
        std::optional<std::string> config(std::string_view) override { return std::string("caf\xc3\xa9\xff"); }
        std::uint32_t session(nvm::SessionOperation, std::string_view, std::string_view, std::string& principal) override {
            principal = "\xff";
            return 0;
        }
        void log(std::uint32_t, std::string_view, const nvm::HeaderPairs&) override {}
        std::uint32_t metric(std::string_view, std::uint32_t, std::int64_t) override { return 0; }
        nvm::ServerRequest request;
    };
    const auto base = [] {
        nvm::ServerRequest request;
        request.request_id = "r";
        request.method = "GET";
        request.target = "/a";
        request.headers = {{"host", "h"}};
        request.peer = "127.0.0.1";
        request.scheme = "http";
        return request;
    };
    std::vector<std::pair<std::string, nvm::ServerRequest>> cases;
    for (const std::string& bad : {std::string("caf\xc3\xa9\xff"), std::string("\xc0\xaf"), std::string("\xed\xa0\x80"),
                                  std::string("\xf4\x90\x80\x80"), std::string("\xe2\x82")}) {
        auto value = base();
        value.headers.push_back({"x-a", bad});
        cases.emplace_back("header value", value);
        auto name = base();
        name.headers.push_back({bad, "v"});
        cases.emplace_back("header name", name);
        auto target = base();
        target.target = "/" + bad;
        cases.emplace_back("target", target);
        auto method = base();
        method.method = bad;
        cases.emplace_back("method", method);
    }
    for (auto& [what, request] : cases) {
        Exchange exchange(request);
        nvm::ApplicationServices services(&exchange, true, true);
        nvm::HostRegistry registry;
        services.register_all(registry);
        expect_error(registry.find("neura.http.server.next", 1)->invoke(nvm::HostRequest{}), host_error::invalid_input,
                     "a request whose " + what + " is not UTF-8");
    }
    auto latin = base();
    latin.headers.push_back({"x-a", "caf\xc3\xa9"});
    Exchange exchange(latin);
    nvm::ApplicationServices services(&exchange, true, true);
    nvm::HostRegistry registry;
    services.register_all(registry);
    const auto request = registry.find("neura.http.server.next", 1)->invoke(nvm::HostRequest{});
    expect_ok(request, "a UTF-8 header value");
    check_equal(request.value.elements.at(4).elements.at(3).bytes, std::string("caf\xc3\xa9"), "value delivered");
    expect_error(registry.find("neura.app.config", 1)->invoke(nvm::HostRequest{0, 0, {text("k")}}),
                 host_error::invalid_input, "a configuration value that is not UTF-8");
    expect_error(registry.find("neura.app.session", 1)->invoke(nvm::HostRequest{0, 0, {i32(1), text("k"), text("")}}),
                 host_error::invalid_input, "a principal that is not UTF-8");
}

// The application services of a server image (src/nvm/app_provider.cpp)
// against a recording exchange.
NEURA_TEST(host, application_services_check_order_and_limits) {
    struct Recorder final : nvm::ServerExchange {
        std::optional<nvm::ServerRequest> next() override {
            nvm::ServerRequest request;
            request.request_id = "r";
            request.method = "POST";
            request.target = "/x?y";
            request.headers = {{"host", "h"}, {"content-type", "text/plain"}};
            request.body_length = 5;
            return request;
        }
        std::uint32_t read_body(std::size_t max, std::string& out) override {
            out = body.substr(0, max);
            body.erase(0, out.size());
            return 0;
        }
        std::uint32_t metric(std::string_view name, std::uint32_t kind, std::int64_t value) override {
            metrics.push_back(std::string(name) + ":" + std::to_string(kind) + ":" + std::to_string(value));
            return 0;
        }
        std::vector<std::string> metrics;
        std::uint32_t respond(std::uint32_t code, const nvm::HeaderPairs& fields, std::string_view content,
                              bool complete) override {
            status = code;
            headers = fields;
            sent += content;
            ended = complete;
            return 0;
        }
        std::uint32_t write_body(std::string_view bytes) override {
            sent += bytes;
            return 0;
        }
        std::uint32_t close_body() override {
            ended = true;
            return 0;
        }
        std::optional<std::string> config(std::string_view key) override {
            if (key == "k") return std::string("v");
            return std::nullopt;
        }
        std::uint32_t session(nvm::SessionOperation, std::string_view, std::string_view, std::string& principal) override {
            principal = "alice";
            return 0;
        }
        void log(std::uint32_t, std::string_view message, const nvm::HeaderPairs&) override { logged = message; }
        std::string body = "hello";
        std::uint32_t status = 0;
        nvm::HeaderPairs headers;
        std::string sent;
        bool ended = false;
        std::string logged;
    };
    const auto flat = [](std::vector<std::string> values) {
        HostValue list;
        for (auto& value : values) list.elements.push_back(text(std::move(value)));
        return list;
    };
    Recorder exchange;
    nvm::ApplicationServices services(&exchange, true, true, 10);
    nvm::HostRegistry registry;
    services.register_all(registry);
    const auto call = [&](std::string_view name, std::vector<HostValue> arguments) {
        return registry.find(name, 1)->invoke(nvm::HostRequest{0, 0, std::move(arguments)});
    };
    expect_error(call("neura.http.server.respond", {i32(200), flat({}), bytes(""), boolean(true)}),
                 host_error::invalid_input, "respond before next");
    const std::vector<HostValue> validate = {i32(1), text("staff"), text("")};
    expect_error(call("neura.app.session", validate), host_error::invalid_input, "unassigned session");
    const auto request = call("neura.http.server.next", {});
    check_equal(call("neura.app.session", validate).value.bytes, std::string("alice"), "session principal");
    expect_error(call("neura.app.session", {i32(0), text("a"), text("")}), host_error::invalid_input, "unknown operation");
    expect_error(call("neura.app.session", {i32(2), text("a"), text(std::string(1025, 'x'))}),
                 host_error::invalid_input, "oversized principal");
    expect_ok(request, "next");
    check_equal(request.value.elements.at(2).bytes, std::string("POST"), "method");
    check_equal(request.value.elements.at(4).elements.size(), std::size_t{4}, "flat header fields");
    expect_error(call("neura.http.server.next", {}), host_error::invalid_input, "a second next");
    check_equal(call("neura.http.server.body.read", {i32(3)}).value.bytes, std::string("hel"), "body read");
    check_equal(call("neura.http.server.body.read", {i32(64)}).value.bytes, std::string("lo"), "body rest");
    check_equal(call("neura.http.server.body.read", {i32(64)}).value.bytes, std::string(), "body end");
    expect_error(call("neura.http.server.respond", {i32(99), flat({}), bytes(""), boolean(true)}),
                 host_error::invalid_input, "status 99");
    expect_error(call("neura.http.server.respond", {i32(200), flat({"Bad Name", "v"}), bytes(""), boolean(true)}),
                 host_error::invalid_input, "header name with a space");
    expect_error(call("neura.http.server.respond", {i32(200), flat({"X", "a\r\nb"}), bytes(""), boolean(true)}),
                 host_error::invalid_input, "header value with CR LF");
    expect_error(call("neura.http.server.respond", {i32(200), flat({"X"}), bytes(""), boolean(true)}),
                 host_error::invalid_input, "odd field list");
    expect_error(call("neura.http.server.respond", {i32(200), flat({}), bytes("01234567890"), boolean(true)}),
                 host_error::too_large, "complete body over S-7");
    // A streamed body is not buffered, so S-7 does not count it.
    expect_ok(call("neura.http.server.respond", {i32(201), flat({"X-A", "1"}), bytes("0123"), boolean(false)}),
              "respond with an open body");
    expect_ok(call("neura.http.server.body.write", {bytes("456789")}), "write up to S-7");
    expect_ok(call("neura.http.server.body.write", {bytes("x")}), "a streamed body past S-7");
    expect_ok(call("neura.http.server.body.close", {}), "close");
    expect_error(call("neura.app.session", validate), host_error::invalid_input, "session after response");
    expect_error(call("neura.http.server.body.write", {bytes("")}), host_error::invalid_input, "write after close");
    check_equal(exchange.status, std::uint32_t{201}, "status sent");
    check_equal(exchange.sent, std::string("0123456789x"), "body sent");
    check(exchange.ended && exchange.headers.size() == 1, "ended with one field");
    const auto found = call("neura.app.config", {text("k")});
    check(found.success && found.value.elements.at(0).bits == 1 && found.value.elements.at(1).bytes == "v", "config");
    check(call("neura.app.config", {text("none")}).value.elements.at(0).bits == 0, "config missing");
    // An answer written over an earlier one, of whatever shape, is the answer
    // written into a new one.
    for (const auto* key : {"k", "none"}) {
        const nvm::HostRequest lookup{0, 0, {text(key)}};
        HostValue filled;
        filled.bits = 7;
        filled.bytes = "an earlier answer";
        filled.elements = {text("one"), text(std::string(100, 'x')), flat({"a", "b"})};
        filled.elements[1].bits = 9;
        filled.elements[1].elements = {text("nested")};
        for (auto kept : {nvm::HostCompletion::ok(filled), nvm::HostCompletion::failed(filled),
                          nvm::HostCompletion::terminate(3)}) {
            registry.find("neura.app.config", 1)->answer(lookup, kept);
            const auto fresh = call("neura.app.config", {text(key)});
            check(kept.success == fresh.success && kept.exit_status == fresh.exit_status && kept.value == fresh.value,
                  std::string("config over an earlier answer: ") + key);
        }
    }
    expect_ok(call("neura.app.log", {i32(2), text("note"), flat({"a", "b"})}), "log");
    check_equal(exchange.logged, std::string("note"), "logged message");
    expect_error(call("neura.app.log", {i32(9), text("x"), flat({})}), host_error::invalid_input, "log level");
    // A field cannot reuse a key of the record itself, which a log pipeline
    // would read in its place.
    for (const auto* reserved : {"time_ms", "level", "request_id", "message", "truncated"}) {
        exchange.logged.clear();
        expect_error(call("neura.app.log", {i32(2), text("forged"), flat({"ok", "1", reserved, "x"})}),
                     host_error::invalid_input, std::string("a field named ") + reserved);
        check(exchange.logged.empty(), std::string("nothing logged for ") + reserved);
    }
    expect_ok(call("neura.app.log", {i32(2), text("note"), flat({"Level", "x", "levels", "y"})}),
              "names that only resemble a reserved key");
    expect_ok(call("neura.app.metric", {text("orders_total"), i32(1), i64(3)}), "counter");
    expect_ok(call("neura.app.metric", {text("queue:depth"), i32(2), i64(-4)}), "gauge");
    expect_error(call("neura.app.metric", {text("9lives"), i32(1), i64(1)}), host_error::invalid_input, "metric name");
    expect_error(call("neura.app.metric", {text("bad-name"), i32(1), i64(1)}), host_error::invalid_input, "dash");
    expect_error(call("neura.app.metric", {text("x"), i32(3), i64(1)}), host_error::invalid_input, "metric kind");
    expect_error(call("neura.app.metric", {text("x"), i32(1), i64(-1)}), host_error::invalid_input, "counter down");
    check(exchange.metrics == std::vector<std::string>{"orders_total:1:3", "queue:depth:2:-4"}, "metrics forwarded");

    nvm::ApplicationServices absent(nullptr, true, true);
    nvm::HostRegistry other;
    absent.register_all(other);
    for (const auto* name : {"neura.http.server.next", "neura.http.server.body.close"}) {
        expect_error(other.find(name, 1)->invoke(nvm::HostRequest{}), host_error::capability_denied, name);
    }
    expect_error(other.find("neura.app.session", 1)->invoke(nvm::HostRequest{0, 0, validate}),
                 host_error::capability_denied, "session without a grant");
    expect_error(other.find("neura.app.config", 1)->invoke(nvm::HostRequest{0, 0, {text("k")}}),
                 host_error::capability_denied, "config without a host");
}


// The internal bindings of Std.Net.Internal.Sockets and Std.Net.Internal.HttpServer
// bind to the providers. Programs cannot import internal modules, so the
// check module is added to a copy of the library.
NEURA_TEST(host, internal_socket_and_server_bindings_match_the_providers) {
    if (!fs::exists(environment.source_dir / "stdlib/std/net/internal/sockets.nra")) return;
    TemporaryDirectory dir("internal-bindings");
    const auto library = dir.path() / "stdlib";
    fs::copy(environment.source_dir / "stdlib", library, fs::copy_options::recursive);
    write_text_file(library / "std/binding-check.nra", R"(import Std.Net.Internal.HttpServer as server;
import Std.Net.Internal.Sockets as sockets;
import Std.Crypto.Internal.LockedMemory as locked;

export let BindingCheck = module (
    export let run = func() {
        last bytes: List<uint8> = new;
        last fields: List<string> = new;
        last results = [sockets.udp_bind("x", 1), sockets.unix_connect("x"), sockets.unix_listen("x"),
                        sockets.unix_datagram("x"), sockets.accept(1 as int64)];
        last counts = [sockets.udp_send_to(1 as int64, "x", 1, bytes), sockets.unix_send_to(1 as int64, "x", bytes),
                       sockets.local_port(1 as int64), sockets.write(1 as int64, bytes)];
        last datagrams = [sockets.udp_receive_from(1 as int64, 1, 0 as int64),
                          sockets.unix_receive_from(1 as int64, 1, 0 as int64)];
        last longs = [sockets.get_option(1 as int64, 1), sockets.send_file(1 as int64, 1 as int64, 0 as int64, 0 as int64)];
        last done = [sockets.set_option(1 as int64, 1, 0 as int64), sockets.close(1 as int64)];
        last resolved = sockets.resolve("x", 0);
        last read = sockets.read(1 as int64, 1, 0 as int64);
        last next = server.next_request();
        last body = server.read_body(1);
        last replies = [server.respond(200 as uint32, fields, bytes, true), server.write_body(bytes), server.close_body(),
                        server.log(0 as uint32, "x", fields)];
        last config = server.config("x");
        last metric = server.metric("x", 1 as uint32, 1 as int64);
        last secret = locked.create(1);
        last secret_done = [locked.write(1 as int64, 0, bytes), locked.release(1 as int64)];
        last secret_read = locked.read(1 as int64, 0, 1);
        last secret_equal = locked.equal(1 as int64, bytes);
        last tls = [sockets.tls_connect("x", 1, 0 as int64, "", fields, ""),
                    sockets.tls_accept(1 as int64, "c", "k", fields, 0 as int64)];
        last tls_read = sockets.tls_read(1 as int64, 1, 0 as int64);
        last tls_write = sockets.tls_write(1 as int64, bytes);
        last tls_close = sockets.tls_close(1 as int64);
    };
);
)");
    const auto source = dir.path() / "check.nra";
    write_text_file(source, R"(import Std.BindingCheck as check;
import Std.Program as program;

export let Check = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        check.run();
        return program.ExitCode.Ok;
    };
);
)");
    const auto canonical = fs::canonical(source);
    auto lowered = neura::lower(neura::read_sources({canonical}, {canonical.parent_path()}, library));
    const auto image = nvr::load(nvr::encode(backend::build(std::move(lowered), {}).image));
    Host host({});
    nvm::ApplicationServices application(nullptr, false, false);
    application.register_all(host.registry);
    nvm::SecretServices secrets(false);
    secrets.register_all(host.registry);
    nvm::bind(image, host.registry);
    check(image.imports.size() >= 35, "every internal binding is reached: " + std::to_string(image.imports.size()));
}

// A replay reads error 15 as a cancel only for the services on the lists in
// trace.cpp, so every service a runner registers as cancellable must be on
// one, and every listed one must exist.
NEURA_TEST(host, cancellable_services_are_classified) {
    Host host(everything());
    nvm::ApplicationServices application(nullptr, true, true);
    application.register_all(host.registry);
    nvm::SqlServices sql(nullptr, true);
    sql.register_all(host.registry);
    nvm::SecretServices secrets(true);
    secrets.register_all(host.registry);
    std::size_t cancellable = 0;
    for (const auto* service : host.registry.all()) {
        const auto& signature = service->signature();
        if (!service->overlapping() || !service->cancellable()) continue;
        ++cancellable;
        check(nvm::cancelled_answer(signature.name, signature.version) != nvm::CancelledAnswer::NotCancellable,
              signature.name + " version " + std::to_string(signature.version) +
                  " is cancellable and on neither list in src/nvm/trace.cpp");
    }
    std::size_t listed = 0;
    for (const auto list : {nvm::CancelledAnswer::Own, nvm::CancelledAnswer::Earlier}) {
        for (const auto& [name, version] : nvm::cancellable_services(list)) {
            ++listed;
            check(host.registry.find(name, version) != nullptr,
                  std::string(name) + " version " + std::to_string(version) + " is listed but not registered");
        }
    }
    check_equal(cancellable, listed, "every listed service is registered as cancellable");
    check(nvm::cancelled_answer("neura.net.tls.read_overlapped", 1) == nvm::CancelledAnswer::Earlier,
          "a TLS read may answer the error of a write a cancel ended");
    check(nvm::cancelled_answer("neura.net.write", 1) == nvm::CancelledAnswer::NotCancellable,
          "version 1 of an overlapping service is not cancellable");
}

// A whole write (neura.net.write version 3; version 4 shares the bound) sends at most
// write_bytes_per_check in one check, even to a peer that reads as fast as
// it can, and then ends the check without an answer, so the driver reads its
// clock and checks the other requests before the write goes on. The peer
// receives no more than the bound times the number of checks, and the one
// answer is still the whole length.
NEURA_TEST(host, started_write_sends_a_bounded_share_in_each_check) {
    constexpr auto bound = nvm::write_bytes_per_check;
    const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
    check(listener >= 0, "listener");
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    check(::bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof address) == 0, "bind");
    check(::listen(listener, 1) == 0, "listen");
    socklen_t length = sizeof address;
    check(::getsockname(listener, reinterpret_cast<sockaddr*>(&address), &length) == 0, "port");
    Host host(everything());
    const auto client =
        host.call("neura.net.connect", {text("127.0.0.1"), i32(ntohs(address.sin_port)), i64(5'000'000'000)});
    expect_ok(client, "connect");
    const int peer = ::accept(listener, nullptr, nullptr);
    check(peer >= 0, "accept");
    std::string data(8 * bound + 4097, '\0');
    for (std::size_t i = 0; i < data.size(); ++i) data[i] = static_cast<char>(i * 7 + i / 251);
    std::atomic<std::size_t> received{0};
    std::string arrived;
    std::thread reader([&] {
        std::string chunk(1 << 20, '\0');
        while (arrived.size() < data.size()) {
            const auto count = ::recv(peer, chunk.data(), chunk.size(), 0);
            if (count <= 0) break;
            arrived.append(chunk.data(), static_cast<std::size_t>(count));
            received.store(arrived.size());
        }
    });
    auto* service = host.registry.find("neura.net.write", 3);
    check(service != nullptr && service->overlapping() && service->cancellable(), "write version 3 overlaps");
    auto started = service->begin(nvm::HostRequest{0, 0, {client.value, bytes(data)}});
    std::size_t checks = 1;
    std::optional<HostCompletion> answer;
    if (auto* done = std::get_if<HostCompletion>(&started)) answer = *done;
    check(!answer, "a write longer than the bound does not finish in its first check");
    auto& operation = std::get<nvm::PendingOperation>(started);
    check(received.load() <= checks * bound, "the first check sent at most the bound");
    while (!answer) {
        const auto interest = std::get<nvm::PosixWait>(operation.wait_source).current();
        pollfd writable{static_cast<int>(interest.descriptor), POLLOUT, 0};
        check(::poll(&writable, 1, 5000) == 1, "the socket becomes writable");
        answer = operation.attempt(false);
        ++checks;
        check(received.load() <= checks * bound,
              "check " + std::to_string(checks) + " left " + std::to_string(received.load()) + " bytes received");
    }
    reader.join();
    expect_ok(*answer, "the started write");
    check_equal(as_i32(answer->value), static_cast<std::int32_t>(data.size()), "one answer, the whole length");
    check(checks >= (data.size() + bound - 1) / bound, "the write took one check per bound or more");
    check(arrived == data, "the peer received every byte in order");
    expect_ok(host.call("neura.net.close", {client.value}), "close");
    ::close(peer);
    ::close(listener);
}

// neura.net.write version 4 writes every byte within a timeout and answers
// [count, code]. To a peer that never reads, an 8 MiB write ends at the
// timeout with the count the socket took, in its blocking form (an image
// without tasks) and in its overlapping one, where the deadline's expire
// answers it; a cancel after some bytes answers [N, 15], and one with none
// taken error 15. Timeout 0 waits without limit. Versions 2 and 3 stay.
NEURA_TEST(host, bounded_write_ends_at_its_timeout_with_the_count_taken) {
    const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
    check(listener >= 0, "listener");
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    check(::bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof address) == 0, "bind");
    check(::listen(listener, 4) == 0, "listen");
    socklen_t length = sizeof address;
    check(::getsockname(listener, reinterpret_cast<sockaddr*>(&address), &length) == 0, "port");
    Host host(everything());
    const auto connect = [&] {
        const auto client =
            host.call("neura.net.connect", {text("127.0.0.1"), i32(ntohs(address.sin_port)), i64(5'000'000'000)});
        expect_ok(client, "connect");
        const int peer = ::accept(listener, nullptr, nullptr);
        check(peer >= 0, "accept");
        return std::pair{client.value, peer};
    };
    const std::string data(8 << 20, 'w');
    const auto count_of = [](const HostCompletion& answer) { return as_i32(answer.value.elements.at(0)); };
    const auto code_of = [](const HostCompletion& answer) { return answer.value.elements.at(1).bits; };
    // Every platform: 0 <= N <= length. Linux only: the socket took a part, 0 < N < length.
    const auto check_count = [&](std::int32_t count, std::string_view what) {
        check(count >= 0 && count <= static_cast<std::int32_t>(data.size()),
              std::string(what) + ": 0 <= N <= length, N " + std::to_string(count));
#ifdef __linux__
        check(count > 0 && count < static_cast<std::int32_t>(data.size()),
              std::string(what) + " (Linux only): 0 < N < length, N " + std::to_string(count));
#endif
    };
    for (const std::uint32_t version : {2u, 3u, 4u}) {
        auto* service = host.registry.find("neura.net.write", version);
        check(service != nullptr && service->overlapping() && service->cancellable(),
              "write version " + std::to_string(version) + " is registered, overlapping and cancellable");
    }

    // The blocking form: a peer that never reads.
    {
        const auto [client, peer] = connect();
        const auto answer = host.call("neura.net.write", {client, bytes(data), i64(200'000'000)}, 4);
        expect_ok(answer, "a timed-out write answers ok");
        check_equal(answer.value.elements.size(), std::size_t{2}, "[count, code]");
        check_equal(code_of(answer), std::uint64_t{host_error::timed_out}, "code 12 at the timeout");
        check_count(count_of(answer), "the blocking write's count");
        std::string received(1 << 20, '\0');
        std::size_t total = 0;
        ::shutdown(peer, SHUT_WR);
        expect_ok(host.call("neura.net.close", {client}), "close");
        for (;;) {
            const auto got = ::recv(peer, received.data(), received.size(), 0);
            if (got <= 0) break;
            total += static_cast<std::size_t>(got);
        }
        check_equal(total, static_cast<std::size_t>(count_of(answer)), "the peer holds exactly the count");
        ::close(peer);
    }

    // The blocking form without a limit, to a peer that reads everything.
    {
        const auto [client, peer] = connect();
        std::size_t total = 0;
        std::thread reader([&, peer = peer] {
            std::string chunk(1 << 20, '\0');
            while (total < data.size()) {
                const auto got = ::recv(peer, chunk.data(), chunk.size(), 0);
                if (got <= 0) break;
                total += static_cast<std::size_t>(got);
            }
        });
        const auto answer = host.call("neura.net.write", {client, bytes(data), i64(0)}, 4);
        reader.join();
        expect_ok(answer, "an unlimited write");
        check_equal(count_of(answer), static_cast<std::int32_t>(data.size()), "every byte");
        check_equal(code_of(answer), std::uint64_t{0}, "code 0");
        check_equal(total, data.size(), "the peer read every byte");
        expect_error(host.call("neura.net.write", {client, bytes("x"), i64(-1)}, 4), host_error::invalid_input,
                     "a negative timeout");
        expect_ok(host.call("neura.net.close", {client}), "close");
        ::close(peer);
    }

    // The shortest timeout: a write the socket takes at once completes in both forms, since each sends before
    // it looks at its deadline.
    auto* service = host.registry.find("neura.net.write", 4);
    {
        const auto [client, peer] = connect();
        const auto blocking = host.call("neura.net.write", {client, bytes("ping"), i64(1)}, 4);
        expect_ok(blocking, "a blocking write of four bytes with a 1 ns timeout");
        check_equal(count_of(blocking), std::int32_t{4}, "the blocking form took every byte");
        check_equal(code_of(blocking), std::uint64_t{0}, "the blocking form answers code 0");
        auto begun = service->begin(nvm::HostRequest{0, 0, {client, bytes("pong"), i64(1)}, nullptr, 1000});
        check(std::holds_alternative<HostCompletion>(begun), "the overlapping form completes at its start");
        const auto& overlapping = std::get<HostCompletion>(begun);
        expect_ok(overlapping, "an overlapping write of four bytes with a 1 ns timeout");
        check_equal(count_of(overlapping), std::int32_t{4}, "the overlapping form took every byte");
        check_equal(code_of(overlapping), std::uint64_t{0}, "the overlapping form answers code 0");
        expect_ok(host.call("neura.net.close", {client}), "close");
        ::close(peer);
    }
    // The same timeout on a write the socket takes in parts: the blocking form makes its first send, of at most
    // one check's 256 KiB, and ends at the deadline before a second, although the socket has room for more.
    {
        const auto [client, peer] = connect();
        const auto blocking = host.call("neura.net.write", {client, bytes(data), i64(1)}, 4);
        expect_ok(blocking, "a blocking write of the whole data with a 1 ns timeout");
        check_equal(code_of(blocking), std::uint64_t{host_error::timed_out}, "code 12 after the first send");
        check(count_of(blocking) >= 0 && count_of(blocking) <= 262144, "at most one send's part was taken");
#ifdef __linux__
        check(count_of(blocking) > 0, "Linux only: the first send took a part");
#endif
        expect_ok(host.call("neura.net.close", {client}), "close");
        ::close(peer);
    }

    // The overlapping form: the deadline's expire answers the count taken; a cancel answers [N, 15] after
    // some bytes and error 15 with none.
    const auto attempt_until_full = [](nvm::PendingOperation& operation) {
        for (;;) {
            const auto interest = std::get<nvm::PosixWait>(operation.wait_source).current();
            pollfd writable{static_cast<int>(interest.descriptor), POLLOUT, 0};
            if (::poll(&writable, 1, 100) == 0) return;
            check(!operation.attempt(false), "a write to a peer that never reads does not finish");
        }
    };
    {
        const auto [client, peer] = connect();
        auto started = service->begin(nvm::HostRequest{0, 0, {client, bytes(data), i64(200'000'000)}, nullptr, 1000});
        auto& operation = std::get<nvm::PendingOperation>(started);
        check_equal(operation.deadline, std::int64_t{200'001'000}, "the deadline is the timeout after the start");
        attempt_until_full(operation);
        const auto answer = operation.expire();
        expect_ok(answer, "the expired write");
        check_equal(code_of(answer), std::uint64_t{host_error::timed_out}, "code 12 at the deadline");
        check_count(count_of(answer), "the count taken before the deadline");
        expect_ok(host.call("neura.net.close", {client}), "close");
        ::close(peer);
    }
    {
        const auto [client, peer] = connect();
        auto started = service->begin(nvm::HostRequest{0, 0, {client, bytes(data), i64(0)}, nullptr, 0});
        auto& operation = std::get<nvm::PendingOperation>(started);
        check(!operation.expire, "no deadline without a timeout");
        attempt_until_full(operation);
        const auto answer = operation.attempt(true);
        check(answer.has_value(), "a cancel answers");
        expect_ok(*answer, "a cancel after some bytes");
        check_equal(code_of(*answer), std::uint64_t{host_error::cancelled}, "code 15");
        check(count_of(*answer) > 0 && count_of(*answer) <= static_cast<std::int32_t>(data.size()),
              "a [N, 15] answer has 0 < N <= length");
        // The socket is full: a second write takes nothing, and a cancel answers error 15.
        auto second = service->begin(nvm::HostRequest{1, 0, {client, bytes("more"), i64(0)}, nullptr, 0});
        auto& waiting = std::get<nvm::PendingOperation>(second);
        const auto nothing = waiting.attempt(true);
        check(nothing.has_value(), "a cancel answers the second write");
        expect_error(*nothing, host_error::cancelled, "a cancel with nothing taken");
        expect_ok(host.call("neura.net.close", {client}), "close");
        ::close(peer);
    }
    ::close(listener);
}

// neura.net.write version 4 answers a send that fails after it sent N > 0
// bytes with [N, code], the error's code, so that the library knows how much
// the peer may hold: an 8 MiB write with a long timeout, waiting for room, to
// a peer that never reads and then closes with the data unread, which resets
// the connection. In the blocking form with a timeout and without one, and
// in the overlapping form. Every platform: 0 < N < length, a code other than
// 0, 12 and 15, and the bytes the peer held unread when it closed are at
// most N. Linux only: the code is 11 (ConnectionReset), since Linux resets a
// connection closed with unread data and reports ECONNRESET or EPIPE.
NEURA_TEST(host, bounded_write_failure_after_bytes_answers_the_count) {
    const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
    check(listener >= 0, "listener");
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    check(::bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof address) == 0, "bind");
    check(::listen(listener, 4) == 0, "listen");
    socklen_t length = sizeof address;
    check(::getsockname(listener, reinterpret_cast<sockaddr*>(&address), &length) == 0, "port");
    Host host(everything());
    const auto connect = [&] {
        const auto client =
            host.call("neura.net.connect", {text("127.0.0.1"), i32(ntohs(address.sin_port)), i64(5'000'000'000)});
        expect_ok(client, "connect");
        const int peer = ::accept(listener, nullptr, nullptr);
        check(peer >= 0, "accept");
        return std::pair{client.value, peer};
    };
    const std::string data(8 << 20, 'r');
    // Waits until the bytes the peer holds unread stop growing (the writer is then waiting for room), and closes
    // it with them unread; returns how many it held. `abortive` sets a zero linger first, which resets the
    // connection on every platform; without it a close with unread data resets it on Linux.
    const auto close_unread = [](int peer, bool abortive) {
        int held = -1;
        for (int same = 0; same < 5;) {
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            int now = 0;
            check(::ioctl(peer, FIONREAD, &now) == 0, "FIONREAD");
            same = now == held ? same + 1 : 0;
            held = now;
        }
        if (abortive) {
            const linger reset{1, 0};
            check(::setsockopt(peer, SOL_SOCKET, SO_LINGER, &reset, sizeof reset) == 0, "SO_LINGER");
        }
        ::close(peer);
        return held;
    };
    const auto check_answer = [&](const HostCompletion& answer, int held, const std::string& what) {
        expect_ok(answer, what + ": a failure after some bytes answers ok, [count, code]");
        check_equal(answer.value.elements.size(), std::size_t{2}, what + ": [count, code]");
        const auto count = as_i32(answer.value.elements.at(0));
        const auto code = answer.value.elements.at(1).bits;
        check(code != 0 && code != host_error::timed_out && code != host_error::cancelled,
              what + ": the failed send's code, not 0, 12 or 15: " + std::to_string(code));
#ifdef __linux__
        check_equal(code, std::uint64_t{host_error::connection_reset}, what + " (Linux only): code 11");
#endif
        check(count > 0 && count < static_cast<std::int32_t>(data.size()),
              what + ": 0 < N < length, N " + std::to_string(count));
        check(held > 0 && held <= count,
              what + ": the peer held 0 < unread <= N, unread " + std::to_string(held) + ", N " + std::to_string(count));
    };

    // The blocking form, with a 30 s timeout and without a limit; the peer closes from another thread while the
    // write waits for room.
    for (const std::int64_t timeout : {std::int64_t{30'000'000'000}, std::int64_t{0}}) {
        const auto [client, peer] = connect();
        int held = 0;
        std::thread closer([&, peer = peer, timeout] { held = close_unread(peer, timeout == 0); });
        const auto answer = host.call("neura.net.write", {client, bytes(data), i64(timeout)}, 4);
        closer.join();
        check_answer(answer, held, "the blocking write with timeout " + std::to_string(timeout));
        expect_ok(host.call("neura.net.close", {client}), "close");
    }

    // The overlapping form: attempted until the socket is full, then the peer closes, and the next attempts
    // answer.
    auto* service = host.registry.find("neura.net.write", 4);
    {
        const auto [client, peer] = connect();
        auto started =
            service->begin(nvm::HostRequest{0, 0, {client, bytes(data), i64(30'000'000'000)}, nullptr, 1000});
        auto& operation = std::get<nvm::PendingOperation>(started);
        for (;;) {
            const auto interest = std::get<nvm::PosixWait>(operation.wait_source).current();
            pollfd writable{static_cast<int>(interest.descriptor), POLLOUT, 0};
            if (::poll(&writable, 1, 100) == 0) break;
            check(!operation.attempt(false), "a write to a peer that never reads does not finish");
        }
        const int held = close_unread(peer, false);
        std::optional<HostCompletion> answer;
        for (int tries = 0; tries < 100 && !answer; ++tries) {
            const auto interest = std::get<nvm::PosixWait>(operation.wait_source).current();
            pollfd writable{static_cast<int>(interest.descriptor), POLLOUT, 0};
            static_cast<void>(::poll(&writable, 1, 100));
            answer = operation.attempt(false);
        }
        check(answer.has_value(), "the overlapping write answers after the reset");
        check_answer(*answer, held, "the overlapping write");
        expect_ok(host.call("neura.net.close", {client}), "close");
    }
    ::close(listener);
}

// Both forms of neura.net.write version 4 stop at the deadline in the same
// way: each sends its first part, of at most 256 KiB, before it first
// compares the clock, and every later part only before the deadline. With a
// 1 ns timeout, 4 MiB to a peer that never reads therefore ends after the
// first part in the blocking form and in the overlapping one, which the
// driver (PendingRequests) expires at its first check without another part,
// although the socket has room. Every platform: each N is at most 256 KiB.
// Linux only: the two N are equal and above 0.
NEURA_TEST(host, bounded_write_forms_stop_at_the_deadline_alike) {
    const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
    check(listener >= 0, "listener");
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    check(::bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof address) == 0, "bind");
    check(::listen(listener, 4) == 0, "listen");
    socklen_t length = sizeof address;
    check(::getsockname(listener, reinterpret_cast<sockaddr*>(&address), &length) == 0, "port");
    Host host(everything());
    const auto connect = [&] {
        const auto client =
            host.call("neura.net.connect", {text("127.0.0.1"), i32(ntohs(address.sin_port)), i64(5'000'000'000)});
        expect_ok(client, "connect");
        const int peer = ::accept(listener, nullptr, nullptr);
        check(peer >= 0, "accept");
        return std::pair{client.value, peer};
    };
    const std::string data(4 << 20, 'd');
    constexpr auto part = static_cast<std::int32_t>(nvm::write_bytes_per_check);
    const auto timed_out_count = [&](const HostCompletion& answer, const std::string& what) {
        expect_ok(answer, what);
        check_equal(answer.value.elements.at(1).bits, std::uint64_t{host_error::timed_out}, what + ": code 12");
        const auto count = as_i32(answer.value.elements.at(0));
        check(count >= 0 && count <= part, what + ": 0 <= N <= 256 KiB, N " + std::to_string(count));
        return count;
    };

    [[maybe_unused]] std::int32_t blocking = 0;
    {
        const auto [client, peer] = connect();
        blocking = timed_out_count(host.call("neura.net.write", {client, bytes(data), i64(1)}, 4), "the blocking form");
        expect_ok(host.call("neura.net.close", {client}), "close");
        ::close(peer);
    }
    [[maybe_unused]] std::int32_t overlapping = 0;
    {
        const auto [client, peer] = connect();
        nvm::SteadyTaskClock clock;
        nvm::PendingRequests pending(clock);
        auto* service = host.registry.find("neura.net.write", 4);
        auto started = service->begin(nvm::HostRequest{1, 0, {client, bytes(data), i64(1)}, nullptr, clock.now()});
        check(std::holds_alternative<nvm::PendingOperation>(started), "4 MiB is not taken at the start");
        check(std::get<nvm::PendingOperation>(started).expire_without_attempt, "the write expires without an attempt");
        pending.add(1, std::move(started), true);
        std::vector<nvm::PendingRequests::Done> done;
        for (int tries = 0; tries < 100 && done.empty(); ++tries) done = pending.wait(std::nullopt);
        check_equal(done.size(), std::size_t{1}, "the overlapping write answers");
        overlapping = timed_out_count(done.at(0).completion, "the overlapping form");
        expect_ok(host.call("neura.net.close", {client}), "close");
        ::close(peer);
    }
#ifdef __linux__
    check(blocking > 0, "Linux only: the blocking form's first send took a part");
    check_equal(overlapping, blocking, "Linux only: the overlapping form's N is the blocking form's");
#endif
    ::close(listener);
}

// A replay holds write version 4's [N, 15] to the rule for error 15: only a
// cancelled request answers it. [N, 12] and other services' tuples are not
// cancelled answers.
NEURA_TEST(host, bounded_write_cancelled_answer_is_a_cancel) {
    const auto pair = [](std::uint32_t count, std::uint32_t code) {
        return HostCompletion::ok(HostValue{0, {}, {i32(static_cast<std::int32_t>(count)), i32(static_cast<std::int32_t>(code))}});
    };
    check(nvm::answers_cancelled("neura.net.write", 4, pair(7, 15)), "[N, 15] is a cancel");
    check(!nvm::answers_cancelled("neura.net.write", 4, pair(7, 12)), "[N, 12] is a timeout");
    check(!nvm::answers_cancelled("neura.net.write", 4, pair(7, 0)), "[N, 0] is a completion");
    check(nvm::answers_cancelled("neura.net.write", 4, HostCompletion::failed(i32(15))), "error 15");
    check(nvm::answers_cancelled("neura.net.write", 2, HostCompletion::failed(i32(15))), "version 2's error 15");
    check(!nvm::answers_cancelled("neura.net.write", 1, HostCompletion::failed(i32(15))), "version 1 is not cancellable");
    check(!nvm::answers_cancelled("neura.net.accept", 3, pair(7, 15)), "accept's tuple is a value");
}


#ifdef NEURA_NVM_TLS
// The DTLS engine admits a datagram only from its peer's address
// (dtls_internal::same_datagram_address). Only IPv4 and IPv6 addresses are
// compared: an AF_UNIX address is longer than the comparison's 16-byte
// buffers, and BIO_ADDR_rawaddress does not bound its output by their size,
// so a Unix address is never the peer and is not copied.
NEURA_TEST(host, dtls_address_comparison_takes_only_ip_families) {
    using nvm::dtls_internal::same_datagram_address;
    const auto make = [](int family, const void* where, std::size_t length, std::uint16_t port) {
        BIO_ADDR* address = BIO_ADDR_new();
        check(address != nullptr && BIO_ADDR_rawmake(address, family, where, length, htons(port)) == 1,
              "BIO_ADDR_rawmake");
        return std::unique_ptr<BIO_ADDR, decltype(&BIO_ADDR_free)>(address, BIO_ADDR_free);
    };
    const unsigned char v4[4] = {127, 0, 0, 1};
    const unsigned char other_v4[4] = {127, 0, 0, 2};
    unsigned char v6[16] = {};
    v6[15] = 1;
    const auto a = make(AF_INET, v4, sizeof v4, 4433);
    check(same_datagram_address(a.get(), make(AF_INET, v4, sizeof v4, 4433).get()), "the same IPv4 address and port");
    check(!same_datagram_address(a.get(), make(AF_INET, v4, sizeof v4, 4434).get()), "another port");
    check(!same_datagram_address(a.get(), make(AF_INET, other_v4, sizeof other_v4, 4433).get()), "another address");
    const auto b = make(AF_INET6, v6, sizeof v6, 4433);
    check(same_datagram_address(b.get(), make(AF_INET6, v6, sizeof v6, 4433).get()), "the same IPv6 address");
    check(!same_datagram_address(a.get(), b.get()), "IPv4 against IPv6");
    check(!same_datagram_address(a.get(), nullptr) && !same_datagram_address(nullptr, a.get()), "no address");
#ifndef _WIN32
    // A path of 100 bytes: copied into a 16-byte buffer it would overflow it.
    const std::string path(100, 'p');
    const auto unix_left = make(AF_UNIX, path.data(), path.size(), 0);
    const auto unix_right = make(AF_UNIX, path.data(), path.size(), 0);
    check(!same_datagram_address(unix_left.get(), unix_right.get()), "two Unix addresses are never the peer");
    check(!same_datagram_address(a.get(), unix_left.get()) && !same_datagram_address(unix_left.get(), a.get()),
          "a Unix address against an IP one");
#endif
}

// The openssl CLI the build was configured with (NEURA_SERVER_TEST_OPENSSL),
// quoted for the shell. Not the first one on PATH: the macOS runners' PATH has
// OpenSSL 1.1.1, whose req -addext repeats an extension that its default
// configuration already adds, and a certificate with a repeated extension
// fails verification.
std::string openssl_cli() {
#ifdef NEURA_TEST_OPENSSL
    return std::string("'") + NEURA_TEST_OPENSSL + "'";
#else
    return "openssl";
#endif
}

// TLS tests generate a synthetic certificate used only on the loopback interface.
struct LoopbackTlsKeys {
    TemporaryDirectory dir{"tls"};
    std::string certificate = (dir.path() / "cert.pem").string();
    std::string key = (dir.path() / "key.pem").string();

    LoopbackTlsKeys() {
        const auto command = openssl_cli() + " req -x509 -newkey rsa:2048 -nodes -keyout '" + key + "' -out '" +
                             certificate + "' -days 2 -subj /CN=localhost "
                             "-addext subjectAltName=IP:127.0.0.1,DNS:localhost "
                             "-addext basicConstraints=critical,CA:TRUE -addext subjectKeyIdentifier=hash >/dev/null 2>&1";
        check(std::system(command.c_str()) == 0, "generate loopback TLS certificate with openssl");
    }
};

HostValue tls_names(std::initializer_list<std::string_view> values) {
    HostValue list;
    for (const auto value : values) list.elements.push_back(text(std::string(value)));
    return list;
}

// A small addressed-BIO prototype. Loopback transport and adverse delivery
// tests live in tests/stdlib/net; this isolates the host protocol boundary.
NEURA_TEST(host, dtls13_addressed_engine_roundtrip_and_deadline) {
    const LoopbackTlsKeys material;
    Host client(everything()), server(everything()), denied_host({});
    auto opening = [&](bool accepting, std::int32_t local, std::int32_t peer) {
        return std::vector<HostValue>{boolean(accepting), text("localhost"), tls_names({}),
            text(material.certificate), text(material.certificate),
            text(material.key), text("127.0.0.1"), i32(local), text("127.0.0.1"), i32(peer),
            i64(5'000'000'000)};
    };
    expect_error(denied_host.call("neura.net.dtls.engine.open", opening(false, 12345, 54321)),
                 host_error::capability_denied, "DTLS requires net");
    const auto c = client.call("neura.net.dtls.engine.open", opening(false, 12345, 54321));
    const auto s = server.call("neura.net.dtls.engine.open", opening(true, 54321, 12345));
    expect_ok(c, "DTLS client open"); expect_ok(s, "DTLS server open");
    expect_error(client.call("neura.net.tls.peer_chain", {c.value}), host_error::permission_denied,
                 "DTLS client chain requires a finished handshake");
    expect_error(server.call("neura.net.tls.peer_chain", {s.value}), host_error::permission_denied,
                 "DTLS listener has no accepted connection yet");
    expect_error(client.call("neura.net.tls.engine.exchange", {c.value, i32(0), bytes(""), bytes("")}),
                 host_error::invalid_input, "DTLS handle cannot enter TLS stream engine");
    auto step = [&](Host& host, HostValue id, int operation, const std::string& inbound, int sender,
                    const std::string& message = "") {
        const auto result = host.call("neura.net.dtls.engine.exchange", {id, i32(operation), bytes(inbound),
            text("127.0.0.1"), i32(sender), bytes(message), i64(5'000'000'000)});
        expect_ok(result, "DTLS engine step");
        check_equal(result.value.elements.at(4).bits, std::uint64_t(0), "DTLS protocol error");
        return result.value;
    };
    std::vector<std::string> to_server, to_client;
    bool client_done = false, server_done = false;
    auto transfer = [](const HostValue& result, std::vector<std::string>& packets) {
        for (const auto& packet : result.elements.at(1).elements) packets.push_back(packet.bytes);
    };
    for (int turn = 0; turn < 100 && !(client_done && server_done); ++turn) {
        if (!client_done) {
            const auto incoming = to_client.empty() ? "" : to_client.front();
            if (!to_client.empty()) to_client.erase(to_client.begin());
            const auto result = step(client, c.value, 0, incoming, 54321);
            transfer(result, to_server);
            client_done = result.elements.at(0).bits == 1;
        }
        if (!server_done) {
            const auto incoming = to_server.empty() ? "" : to_server.front();
            if (!to_server.empty()) to_server.erase(to_server.begin());
            const auto result = step(server, s.value, 0, incoming, 12345);
            transfer(result, to_client);
            server_done = result.elements.at(0).bits == 1;
        }
    }
    check(client_done && server_done, "DTLS 1.3 handshake with address cookie");
    // Both sides verified the other's self-signed certificate (mutual DTLS).
    std::string expected_der;
    {
        // A lambda, not &std::fclose: GCC warns that fclose's attributes are
        // dropped when its type is a template argument.
        const auto close_file = [](FILE* opened) { std::fclose(opened); };
        std::unique_ptr<FILE, decltype(close_file)> file(std::fopen(material.certificate.c_str(), "r"), close_file);
        check(file != nullptr, "open loopback certificate");
        std::unique_ptr<X509, decltype(&X509_free)> parsed(PEM_read_X509(file.get(), nullptr, nullptr, nullptr),
                                                          X509_free);
        check(parsed != nullptr, "parse loopback certificate");
        unsigned char* der = nullptr;
        const int size = i2d_X509(parsed.get(), &der);
        check(size > 0, "encode loopback certificate");
        expected_der.assign(reinterpret_cast<const char*>(der), static_cast<std::size_t>(size));
        OPENSSL_free(der);
    }
    for (auto* side : {&client, &server}) {
        const auto chain = side->call("neura.net.tls.peer_chain", {side == &client ? c.value : s.value});
        expect_ok(chain, "DTLS verified chain after the handshake");
        check_equal(chain.value.elements.size(), std::size_t{1}, "self-signed DTLS chain length");
        check(chain.value.elements.at(0).bytes == expected_der, "DTLS chain is the verified certificate");
    }
    expect_error(client.call("neura.net.dtls.engine.exchange", {c.value, i32(2), bytes(""), text(""), i32(0),
        bytes(std::string(16384, 'x')), i64(5'000'000'000)}), host_error::invalid_input,
        "application messages above the negotiated data MTU fail without poisoning the engine");
    const auto sent = step(client, c.value, 2, "", 54321, "message");
    transfer(sent, to_server);
    bool received = false;
    for (const auto& packet : to_server) {
        const auto stranger = step(server, s.value, 1, packet, 12346);
        check_equal(stranger.elements.at(0).bits, std::uint64_t(0), "unexpected sender dropped");
        const auto truncated = step(server, s.value, 1, packet.substr(0, 3), 12345);
        check_equal(truncated.elements.at(0).bits, std::uint64_t(0), "truncated record dropped");
        const auto result = step(server, s.value, 1, packet, 12345);
        if (result.elements.at(0).bits == 1) {
            check_equal(result.elements.at(2).bytes, std::string("message"), "DTLS plaintext");
            received = true;
            const auto replayed = step(server, s.value, 1, packet, 12345);
            check_equal(replayed.elements.at(0).bits, std::uint64_t(0), "replayed record dropped");
        }
    }
    check(received, "DTLS datagram delivered");
    expect_ok(client.call("neura.net.dtls.engine.release", {c.value}), "DTLS client release");
    expect_ok(server.call("neura.net.dtls.engine.release", {s.value}), "DTLS server release");
    auto quiet_args = opening(false, 12345, 54321);
    quiet_args.back() = i64(1);
    const auto quiet = client.call("neura.net.dtls.engine.open", quiet_args);
    expect_ok(quiet, "deadline engine");
    expect_error(client.call("neura.net.dtls.engine.exchange", {quiet.value, i32(0), bytes(""), text(""), i32(0),
                 bytes(""), i64(5'000'000'000)}), host_error::timed_out, "open expiry cannot be extended by exchange");
    expect_ok(client.call("neura.net.dtls.engine.release", {quiet.value}), "release expired engine");
}

// A read whose deadline passed while a peer datagram was on its way still
// processes it once. When that datagram is a KeyUpdate, the answer the read
// produces (the reply KeyUpdate and ACK) is returned with TimedOut instead of
// being drained and dropped, and the peer's KeyUpdate then completes.
NEURA_TEST(host, dtls13_expired_read_returns_the_answers_it_produced) {
    const LoopbackTlsKeys material;
    Host client(everything()), server(everything());
    auto opening = [&](bool accepting, std::int32_t local, std::int32_t peer) {
        return std::vector<HostValue>{boolean(accepting), text("localhost"), tls_names({}),
            text(material.certificate), text(material.certificate),
            text(material.key), text("127.0.0.1"), i32(local), text("127.0.0.1"), i32(peer),
            i64(5'000'000'000)};
    };
    const auto c = client.call("neura.net.dtls.engine.open", opening(false, 12345, 54321));
    const auto s = server.call("neura.net.dtls.engine.open", opening(true, 54321, 12345));
    expect_ok(c, "DTLS client open"); expect_ok(s, "DTLS server open");
    auto exchange = [&](Host& host, HostValue id, int operation, const std::string& inbound, int sender,
                        std::int64_t timeout = 5'000'000'000, const std::string& message = "") {
        return host.call("neura.net.dtls.engine.exchange", {id, i32(operation), bytes(inbound),
            text("127.0.0.1"), i32(sender), bytes(message), i64(timeout)});
    };
    auto step = [&](Host& host, HostValue id, int operation, const std::string& inbound, int sender) {
        const auto result = exchange(host, id, operation, inbound, sender);
        expect_ok(result, "DTLS engine step");
        check_equal(result.value.elements.at(4).bits, std::uint64_t(0), "DTLS protocol error");
        return result.value;
    };
    auto packets = [](const HostValue& result) {
        std::vector<std::string> out;
        for (const auto& packet : result.elements.at(1).elements) out.push_back(packet.bytes);
        return out;
    };
    std::vector<std::string> to_server, to_client;
    bool client_done = false, server_done = false;
    for (int turn = 0; turn < 100 && !(client_done && server_done); ++turn) {
        if (!client_done) {
            const auto incoming = to_client.empty() ? "" : to_client.front();
            if (!to_client.empty()) to_client.erase(to_client.begin());
            const auto result = step(client, c.value, 0, incoming, 54321);
            for (auto& packet : packets(result)) to_server.push_back(std::move(packet));
            client_done = result.elements.at(0).bits == 1;
        }
        if (!server_done) {
            const auto incoming = to_server.empty() ? "" : to_server.front();
            if (!to_server.empty()) to_server.erase(to_server.begin());
            const auto result = step(server, s.value, 0, incoming, 12345);
            for (auto& packet : packets(result)) to_client.push_back(std::move(packet));
            server_done = result.elements.at(0).bits == 1;
        }
    }
    check(client_done && server_done, "DTLS 1.3 handshake");
    // Let the tail of the handshake (the server's ACK of the client Finished) reach the client.
    for (const auto& packet : to_client) step(client, c.value, 1, packet, 54321);
    to_client.clear();
    to_server.clear();

    // The client requests a KeyUpdate; its record waits on the wire.
    const auto update = step(client, c.value, 4, "", 54321);
    check_equal(update.elements.at(0).bits, std::uint64_t(0), "the KeyUpdate waits for its ACK");
    const auto requests = packets(update);
    check(!requests.empty(), "the KeyUpdate is sent");

    // The server's read expires before the record arrives.
    const auto waiting = exchange(server, s.value, 1, "", 0, 30'000'000);
    if (waiting.success) check_equal(waiting.value.elements.at(0).bits, std::uint64_t(0), "the read waits");
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    if (!waiting.success) {
        // The 30 ms deadline passed before the first call returned.
        expect_error(waiting, host_error::timed_out, "the first read call expired");
        check(false, "the read was started before its deadline");
    }
    std::vector<std::string> answers;
    for (const auto& packet : requests) {
        const auto late = exchange(server, s.value, 1, packet, 12345);
        expect_ok(late, "an expired read given a late datagram answers with its packets");
        check_equal(late.value.elements.at(0).bits, std::uint64_t(0), "the late datagram completes no message");
        check_equal(late.value.elements.at(4).bits, std::uint64_t(host_error::timed_out), "the read reports TimedOut");
        for (auto& answer : packets(late.value)) answers.push_back(std::move(answer));
        // Later datagrams of the same flight go to a read started afresh.
        const auto again = exchange(server, s.value, 1, "", 0, 30'000'000);
        if (again.success) check_equal(again.value.elements.at(0).bits, std::uint64_t(0), "the read waits again");
        std::this_thread::sleep_for(std::chrono::milliseconds(80));
    }
    check(!answers.empty(), "the late KeyUpdate produced the server's answer");

    // Those answers complete the client's KeyUpdate: nothing was lost.
    bool updated = false;
    for (const auto& answer : answers) {
        const auto result = step(client, c.value, 4, answer, 54321);
        for (auto& packet : packets(result)) to_server.push_back(std::move(packet));
        updated = updated || result.elements.at(0).bits == 1;
    }
    check(updated, "the client's KeyUpdate completes with the answers of the expired read");

    // The association stays usable after the expired read.
    const auto sent = exchange(client, c.value, 2, "", 54321, 5'000'000'000, "message");
    expect_ok(sent, "DTLS write after the KeyUpdate");
    for (auto& packet : packets(sent.value)) to_server.push_back(std::move(packet));
    bool received = false;
    for (const auto& packet : to_server) {
        const auto result = step(server, s.value, 1, packet, 12345);
        if (result.elements.at(0).bits == 1) {
            check_equal(result.elements.at(2).bytes, std::string("message"), "DTLS plaintext after the expired read");
            received = true;
            break;
        }
    }
    check(received, "the association stays usable after the expired read");
    expect_ok(client.call("neura.net.dtls.engine.release", {c.value}), "DTLS client release");
    expect_ok(server.call("neura.net.dtls.engine.release", {s.value}), "DTLS server release");
}

// A DTLS 1.3 HelloRetryRequest: a plaintext handshake record (type 22) whose
// ServerHello (type 2) carries the RFC 8446 section 4.1.3 random, with a
// cookie extension (44). Offsets follow the 13-byte DTLSPlaintext header and
// the 12-byte DTLS handshake header.
bool dtls_hello_retry_with_cookie(const std::string& packet) {
    static const std::string magic = [] {
        const unsigned char bytes[] = {0xcf, 0x21, 0xad, 0x74, 0xe5, 0x9a, 0x61, 0x11, 0xbe, 0x1d, 0x8c,
                                       0x02, 0x1e, 0x65, 0xb8, 0x91, 0xc2, 0xa2, 0x11, 0x16, 0x7a, 0xbb,
                                       0x8c, 0x5e, 0x07, 0x9e, 0x09, 0xe2, 0xc8, 0xa8, 0x33, 0x9c};
        return std::string(reinterpret_cast<const char*>(bytes), sizeof bytes);
    }();
    const auto byte = [&](std::size_t at) { return static_cast<unsigned char>(packet.at(at)); };
    if (packet.size() < 13 + 12 + 2 + 32 + 1 || byte(0) != 22 || byte(13) != 2) return false;
    std::size_t at = 13 + 12 + 2;
    if (packet.compare(at, 32, magic) != 0) return false;
    at += 32;
    at += 1 + byte(at); // legacy_session_id_echo
    at += 2 + 1;        // cipher_suite, legacy_compression_method
    if (at + 2 > packet.size()) return false;
    const std::size_t end = std::min(packet.size(), at + 2 + (std::size_t{byte(at)} << 8 | byte(at + 1)));
    for (at += 2; at + 4 <= end;) {
        const auto type = std::size_t{byte(at)} << 8 | byte(at + 1);
        if (type == 44) return true;
        at += 4 + (std::size_t{byte(at + 2)} << 8 | byte(at + 3));
    }
    return false;
}

// The server answers a cookie-less first flight with a stateless
// HelloRetryRequest only. The provider admits datagrams only from the
// configured peer address, so an unvalidated source here is a first flight
// claiming that address whose sender never sees the cookie.
NEURA_TEST(host, dtls13_server_validates_the_address_before_its_handshake_flight) {
    const LoopbackTlsKeys material;
    Host client(everything()), server(everything());
    auto opening = [&](bool accepting, std::int32_t local, std::int32_t peer) {
        return std::vector<HostValue>{boolean(accepting), text("localhost"), tls_names({}),
            text(accepting ? "" : material.certificate), text(material.certificate), text(material.key),
            text("127.0.0.1"), i32(local), text("127.0.0.1"), i32(peer), i64(5'000'000'000)};
    };
    auto step = [&](Host& host, const HostValue& id, const std::string& inbound, int sender) {
        const auto result = host.call("neura.net.dtls.engine.exchange", {id, i32(0), bytes(inbound),
            text("127.0.0.1"), i32(sender), bytes(""), i64(5'000'000'000)});
        expect_ok(result, "DTLS handshake step");
        check_equal(result.value.elements.at(4).bits, std::uint64_t(0), "DTLS protocol error");
        return result.value;
    };
    auto packets = [](const HostValue& result) {
        std::vector<std::string> out;
        for (const auto& packet : result.elements.at(1).elements) out.push_back(packet.bytes);
        return out;
    };
    const auto c = client.call("neura.net.dtls.engine.open", opening(false, 12345, 54321));
    const auto s = server.call("neura.net.dtls.engine.open", opening(true, 54321, 12345));
    expect_ok(c, "DTLS client open"); expect_ok(s, "DTLS server open");

    const auto first_flight = packets(step(client, c.value, "", 54321));
    check(!first_flight.empty(), "client first flight");
    std::vector<std::string> answers;
    for (const auto& packet : first_flight) {
        const auto answer = packets(step(server, s.value, packet, 12345));
        answers.insert(answers.end(), answer.begin(), answer.end());
    }
    check_equal(answers.size(), std::size_t{1}, "a cookie-less first flight gets one datagram");
    check(dtls_hello_retry_with_cookie(answers.at(0)), "the datagram is a HelloRetryRequest with a cookie");
    check(answers.at(0).size() < 400, "the HelloRetryRequest does not amplify the first flight");
    expect_error(server.call("neura.net.tls.peer_chain", {s.value}), host_error::permission_denied,
                 "no connection was accepted for the unvalidated flight");

    // Until the cookie returns, the server sends nothing but HelloRetryRequests
    // for this address: not for a replay of the flight (as a spoofing sender
    // would send), not over a retransmission interval, and it accepts no
    // connection. OpenSSL 4.1's listener is not strictly stateless here: it
    // retransmits the HelloRetryRequest and briefly ignores further first
    // flights from the same address (docs/runtime/NVM.md, DTLS services).
    std::vector<std::string> unvalidated;
    for (const auto& packet : first_flight) {
        const auto answer = packets(step(server, s.value, packet, 12345));
        unvalidated.insert(unvalidated.end(), answer.begin(), answer.end());
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1200));
    const auto idle = packets(step(server, s.value, "", 0));
    unvalidated.insert(unvalidated.end(), idle.begin(), idle.end());
    check(unvalidated.size() <= 2, "at most one answer to the replay and one retransmission");
    for (const auto& packet : unvalidated) {
        check(dtls_hello_retry_with_cookie(packet), "an unvalidated address gets only HelloRetryRequests");
    }
    expect_error(server.call("neura.net.tls.peer_chain", {s.value}), host_error::permission_denied,
                 "still no connection for the unvalidated flight");

    // The client returns the cookie; only then does the server answer with
    // its handshake flight, and the handshake completes.
    bool client_done = false, server_done = false, validated_flight = false;
    std::vector<std::string> to_server, to_client{answers.at(0)};
    for (int turn = 0; turn < 100 && !(client_done && server_done); ++turn) {
        if (!client_done) {
            const auto incoming = to_client.empty() ? "" : to_client.front();
            if (!to_client.empty()) to_client.erase(to_client.begin());
            const auto result = step(client, c.value, incoming, 54321);
            for (auto& packet : packets(result)) to_server.push_back(std::move(packet));
            client_done = as_i32(result.elements.at(0)) == 1;
        }
        if (!server_done) {
            const auto incoming = to_server.empty() ? "" : to_server.front();
            if (!to_server.empty()) to_server.erase(to_server.begin());
            const auto result = step(server, s.value, incoming, 12345);
            for (auto& packet : packets(result)) {
                validated_flight = validated_flight || !dtls_hello_retry_with_cookie(packet);
                to_client.push_back(std::move(packet));
            }
            server_done = as_i32(result.elements.at(0)) == 1;
        }
    }
    check(validated_flight, "the server sent its handshake flight after the cookie round trip");
    check(client_done && server_done, "the handshake completes after the cookie round trip");
    expect_ok(client.call("neura.net.dtls.engine.release", {c.value}), "DTLS client release");
    expect_ok(server.call("neura.net.dtls.engine.release", {s.value}), "DTLS server release");
}

// A first flight that claims the peer's address (a spoofing sender that never
// sees the cookie) is not ignored state-free by OpenSSL 4.1's listener: the
// real peer's own first flight from that address goes unanswered for a while.
// This bounds that stall: one of the peer's retransmissions gets a cookie.
NEURA_TEST(host, dtls13_unvalidated_flight_only_delays_the_peer) {
    const LoopbackTlsKeys material;
    Host spoofer(everything()), client(everything()), server(everything());
    auto opening = [&](bool accepting) {
        return std::vector<HostValue>{boolean(accepting), text("localhost"), tls_names({}),
            text(accepting ? "" : material.certificate), text(material.certificate), text(material.key),
            text("127.0.0.1"), i32(accepting ? 54321 : 12345), text("127.0.0.1"), i32(accepting ? 12345 : 54321),
            i64(20'000'000'000)};
    };
    auto step = [&](Host& host, const HostValue& id, const std::string& inbound, int sender) {
        const auto result = host.call("neura.net.dtls.engine.exchange", {id, i32(0), bytes(inbound),
            text("127.0.0.1"), i32(sender), bytes(""), i64(20'000'000'000)});
        expect_ok(result, "DTLS handshake step");
        std::vector<std::string> out;
        for (const auto& packet : result.value.elements.at(1).elements) out.push_back(packet.bytes);
        return out;
    };
    const auto forged = spoofer.call("neura.net.dtls.engine.open", opening(false));
    const auto c = client.call("neura.net.dtls.engine.open", opening(false));
    const auto s = server.call("neura.net.dtls.engine.open", opening(true));
    expect_ok(forged, "spoofing client open"); expect_ok(c, "client open"); expect_ok(s, "server open");
    for (const auto& packet : step(spoofer, forged.value, "", 54321)) step(server, s.value, packet, 12345);
    bool answered = false;
    auto flight = step(client, c.value, "", 54321);
    const auto started = std::chrono::steady_clock::now();
    for (int round = 0; round < 6 && !answered; ++round) {
        for (const auto& packet : flight) {
            for (const auto& answer : step(server, s.value, packet, 12345)) {
                answered = answered || dtls_hello_retry_with_cookie(answer);
            }
        }
        if (answered) break;
        // Let the client's retransmission timer (1 s, doubling) expire.
        do {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            flight = step(client, c.value, "", 54321);
        } while (flight.empty() && std::chrono::steady_clock::now() - started < std::chrono::seconds(15));
    }
    check(answered, "a retransmitted first flight from the peer gets a HelloRetryRequest");
    check(std::chrono::steady_clock::now() - started < std::chrono::seconds(10), "the stall is bounded");
    for (auto* host : {&spoofer, &client}) {
        host->call("neura.net.dtls.engine.release", {host == &spoofer ? forged.value : c.value});
    }
    server.call("neura.net.dtls.engine.release", {s.value});
}

// TLS client and server streams (src/nvm/tls_provider.cpp) against each
// other, with a certificate the openssl command generates.
NEURA_TEST(host, tls_streams_verify_peers_and_negotiate_alpn) {
    const LoopbackTlsKeys material;
    const auto& certificate = material.certificate;
    const auto& key = material.key;
    Host server(everything());
    const auto listener = server.call("neura.net.listen", {text("127.0.0.1"), i32(0)});
    expect_ok(listener, "listen");
    const auto port = server.call("neura.net.local_port", {listener.value});
    std::vector<std::string> served;
    // A jthread, so that a failed check below joins it instead of destroying
    // a joinable thread, which would end the whole run in std::terminate.
    std::jthread acceptor([&] {
        for (int attempt = 0; attempt < 3; ++attempt) {
            const auto accepted = server.call("neura.net.tls.accept", {listener.value, text(certificate), text(key),
                                                                       tls_names({"h2", "http/1.1"}), i64(10'000'000'000)});
            if (!accepted.success) {
                served.push_back("failed");
                continue;
            }
            const auto id = accepted.value.elements.at(0);
            served.push_back(accepted.value.elements.at(1).bytes);
            const auto got = server.call("neura.net.tls.read", {id, i32(64), i64(5'000'000'000)});
            server.call("neura.net.tls.write", {id, bytes("pong:" + got.value.bytes)});
            server.call("neura.net.tls.close", {id});
        }
    });
    Host client(everything());
    const auto connected = client.call("neura.net.tls.connect", {text("127.0.0.1"), port.value, i64(10'000'000'000),
                                                                 text(""), tls_names({"http/1.1"}), text(certificate)});
    expect_ok(connected, "verified connect");
    check_equal(connected.value.elements.at(1).bytes, std::string("http/1.1"), "client sees the ALPN choice");
    const auto id = connected.value.elements.at(0);
    check_equal(as_i32(client.call("neura.net.tls.write", {id, bytes("ping")}).value), 4, "tls write");
    check_equal(client.call("neura.net.tls.read", {id, i32(64), i64(5'000'000'000)}).value.bytes,
                std::string("pong:ping"), "tls read");
    check_equal(client.call("neura.net.tls.read", {id, i32(64), i64(5'000'000'000)}).value.bytes, std::string(),
                "empty at the end");
    expect_ok(client.call("neura.net.tls.close", {id}), "tls close");
    expect_error(client.call("neura.net.tls.close", {id}), host_error::invalid_input, "closed twice");

    expect_error(client.call("neura.net.tls.connect", {text("127.0.0.1"), port.value, i64(10'000'000'000), text(""),
                                                       tls_names({}), text("")}),
                 host_error::permission_denied, "a self-signed peer is not in the system store");
    expect_error(client.call("neura.net.tls.connect", {text("127.0.0.1"), port.value, i64(10'000'000'000),
                                                       text("other.example"), tls_names({}), text(certificate)}),
                 host_error::permission_denied, "a name the certificate does not carry");
    acceptor.join();
    check(served.size() == 3 && served[0] == "http/1.1", "the server chose http/1.1 first");
    expect_error(client.call("neura.net.tls.connect", {text("127.0.0.1"), i32(0), i64(0), text(""), tls_names({}),
                                                       text("")}),
                 host_error::invalid_input, "port 0");
    Host nothing({});
    expect_error(nothing.call("neura.net.tls.connect", {text("127.0.0.1"), i32(443), i64(0), text(""), tls_names({}),
                                                        text("")}),
                 host_error::capability_denied, "tls denied");
}

#ifdef __linux__
NEURA_TEST(ktls, both_directions_transfer_over_kernel_records) {
    const LoopbackTlsKeys material;
    constexpr auto wait = 2'000'000'000LL;
    Host server(everything());
    Host client(everything());
    const auto listener = server.call("neura.net.listen", {text("127.0.0.1"), i32(0)});
    expect_ok(listener, "listen");
    const auto port = server.call("neura.net.local_port", {listener.value});
    expect_ok(port, "port");
    HostCompletion accepted;
    std::jthread acceptor([&] {
        accepted = server.call("neura.net.tls.accept", {listener.value, text(material.certificate), text(material.key),
            tls_names({}), i64(wait), i32(13), i32(13), text(material.certificate), boolean(true)}, 2);
    });
    const auto connected = client.call("neura.net.tls.connect", {text("127.0.0.1"), port.value, i64(wait),
        text("localhost"), tls_names({}), text(material.certificate), i32(13), i32(13),
        text(material.certificate), text(material.key), boolean(true)}, 2);
    acceptor.join();
    expect_ok(connected, "connected kTLS client");
    expect_ok(accepted, "accepted kTLS peer");
    const auto from = connected.value.elements.at(0);
    const auto to = accepted.value.elements.at(0);
    expect_ok(client.call("neura.net.tls.kernel_offload", {from}), "client offload in both directions");
    expect_ok(server.call("neura.net.tls.kernel_offload", {to}), "server offload in both directions");
    expect_ok(client.call("neura.net.tls.write", {from, bytes("ping")}), "client kTLS write");
    check_equal(server.call("neura.net.tls.read", {to, i32(64), i64(wait)}).value.bytes,
                std::string("ping"), "server kTLS read");
    expect_ok(server.call("neura.net.tls.write", {to, bytes("pong")}), "server kTLS write");
    check_equal(client.call("neura.net.tls.read", {from, i32(64), i64(wait)}).value.bytes,
                std::string("pong"), "client kTLS read");
    expect_ok(client.call("neura.net.tls.shutdown_write", {from, i64(wait)}), "kTLS close_notify");
    const auto end = server.call("neura.net.tls.read", {to, i32(64), i64(wait)});
    expect_ok(end, "orderly end of kTLS stream");
    check(end.value.bytes.empty(), "close_notify is an orderly end");
    expect_ok(client.call("neura.net.tls.close", {from}), "close client kTLS stream");
    expect_ok(server.call("neura.net.tls.close", {to}), "close server kTLS stream");
}

// Run by tests/stdlib/net-tls/ktls.py instead of the ktls suite when the
// kernel or OpenSSL cannot offload TLS records: both endpoints request
// offload, kernel_offload reports Unsupported (docs/runtime/NVM.md), and the
// streams keep carrying records through OpenSSL in user space.
NEURA_TEST(ktls_refusal, offload_reports_unsupported_and_the_stream_stays_usable) {
    const LoopbackTlsKeys material;
    constexpr auto wait = 2'000'000'000LL;
    Host server(everything());
    Host client(everything());
    const auto listener = server.call("neura.net.listen", {text("127.0.0.1"), i32(0)});
    expect_ok(listener, "listen");
    const auto port = server.call("neura.net.local_port", {listener.value});
    expect_ok(port, "port");
    HostCompletion accepted;
    std::jthread acceptor([&] {
        accepted = server.call("neura.net.tls.accept", {listener.value, text(material.certificate), text(material.key),
            tls_names({}), i64(wait), i32(13), i32(13), text(""), boolean(true)}, 2);
    });
    const auto connected = client.call("neura.net.tls.connect", {text("127.0.0.1"), port.value, i64(wait),
        text("localhost"), tls_names({}), text(material.certificate), i32(13), i32(13), text(""), text(""),
        boolean(true)}, 2);
    acceptor.join();
    expect_ok(connected, "a handshake that requests offload completes without it");
    expect_ok(accepted, "an accept that requests offload completes without it");
    const auto from = connected.value.elements.at(0);
    const auto to = accepted.value.elements.at(0);
    expect_error(client.call("neura.net.tls.kernel_offload", {from}), host_error::unsupported,
                 "client offload is refused");
    expect_error(server.call("neura.net.tls.kernel_offload", {to}), host_error::unsupported,
                 "server offload is refused");
    expect_ok(client.call("neura.net.tls.write", {from, bytes("ping")}), "client write after the refusal");
    check_equal(server.call("neura.net.tls.read", {to, i32(64), i64(wait)}).value.bytes,
                std::string("ping"), "server read after the refusal");
    expect_ok(server.call("neura.net.tls.write", {to, bytes("pong")}), "server write after the refusal");
    check_equal(client.call("neura.net.tls.read", {from, i32(64), i64(wait)}).value.bytes,
                std::string("pong"), "client read after the refusal");
    expect_error(client.call("neura.net.tls.kernel_offload", {from}), host_error::unsupported,
                 "offload stays refused after traffic");
    expect_ok(client.call("neura.net.tls.shutdown_write", {from, i64(wait)}), "close_notify after the refusal");
    const auto end = server.call("neura.net.tls.read", {to, i32(64), i64(wait)});
    expect_ok(end, "orderly end after the refusal");
    check(end.value.bytes.empty(), "close_notify is an orderly end");
    expect_ok(client.call("neura.net.tls.close", {from}), "close client stream");
    expect_ok(server.call("neura.net.tls.close", {to}), "close server stream");
    expect_ok(server.call("neura.net.close", {listener.value}), "close listener");

    // The same refusal through TlsStream.enable_kernel_offload, which must
    // return the Io error Unsupported and leave the stream usable.
    const auto image = build_with_library(environment,
        environment.source_dir / "tests/stdlib/net-tls/loopback/ktls-refusal.nra");
    Host native_server(everything());
    Host nra_client(everything());
    const auto public_listener = native_server.call("neura.net.listen", {text("127.0.0.1"), i32(0)});
    expect_ok(public_listener, "listen for the public client");
    const auto public_port = native_server.call("neura.net.local_port", {public_listener.value});
    expect_ok(public_port, "public client port");
    HostCompletion served;
    HostCompletion server_offload;
    HostCompletion ping;
    HostCompletion server_end;
    std::jthread serving([&] {
        served = native_server.call("neura.net.tls.accept", {public_listener.value, text(material.certificate),
            text(material.key), tls_names({}), i64(3'000'000'000), i32(13), i32(13), text(""), boolean(true)}, 2);
        if (!served.success) return;
        const auto peer = served.value.elements.at(0);
        server_offload = native_server.call("neura.net.tls.kernel_offload", {peer});
        ping = native_server.call("neura.net.tls.read", {peer, i32(4), i64(wait)});
        if (ping.success && ping.value.bytes == "ping") native_server.call("neura.net.tls.write", {peer, bytes("pong")});
        server_end = native_server.call("neura.net.tls.read", {peer, i32(64), i64(wait)});
    });
    const auto address = "127.0.0.1:" + std::to_string(as_i32(public_port.value));
    const auto client_run = nvm::run(image, nvm::bind(image, nra_client.registry),
        std::vector<std::string>{address, material.certificate});
    serving.join();
    check(client_run.completed && client_run.status == 0,
          "public client completed: " + describe_trap(client_run, image));
    expect_ok(served, "public client handshake");
    expect_error(server_offload, host_error::unsupported, "server offload is refused for the public client");
    check_equal(ping.value.bytes, std::string("ping"), "public client write after the refusal");
    check_equal(nra_client.output.contents(), std::string("Unsupported pong\n"), "public refusal and round trip");
    expect_ok(server_end, "public client close_notify");
    check(server_end.value.bytes.empty(), "public client close_notify is an orderly end");
    native_server.call("neura.net.tls.close", {served.value.elements.at(0)});
    native_server.call("neura.net.close", {public_listener.value});
}
#endif

// Neither side reads records after the handshake. A backpressured write must
// time out and make the stream unusable, including streams from both versions.
NEURA_TEST(host, tls_write_deadlines_cover_connect_and_accept_versions) {
    const LoopbackTlsKeys material;
    constexpr auto budget = 150'000'000LL;
    for (const auto version : {1u, 2u}) {
        for (const bool write_server : {false, true}) {
            Host server(everything());
            Host client(everything());
            const auto listener = server.call("neura.net.listen", {text("127.0.0.1"), i32(0)});
            expect_ok(listener, "listen for blocked TLS writes");
            const auto port = server.call("neura.net.local_port", {listener.value});
            auto accept_args = std::vector<HostValue>{listener.value, text(material.certificate), text(material.key),
                                                       tls_names({}), i64(budget)};
            auto connect_args = std::vector<HostValue>{text("127.0.0.1"), port.value, i64(budget), text("localhost"),
                                                        tls_names({}), text(material.certificate)};
            if (version == 2) {
                accept_args.insert(accept_args.end(), {i32(13), i32(13), text(""), boolean(false)});
                connect_args.insert(connect_args.end(), {i32(13), i32(13), text(""), text(""), boolean(false)});
            }
            HostCompletion accepted;
            std::jthread worker([&] { accepted = server.call("neura.net.tls.accept", accept_args, version); });
            const auto connected = client.call("neura.net.tls.connect", connect_args, version);
            worker.join();
            expect_ok(connected, "connect for blocked TLS write");
            expect_ok(accepted, "accept for blocked TLS write");
            auto& writer = write_server ? server : client;
            const auto id = (write_server ? accepted : connected).value.elements.at(0);
            expect_error(writer.call("neura.net.tls.write", {id, bytes("x"), i64(0)}, 2),
                         host_error::invalid_input, "write v2 refuses unlimited timeout");
            const auto started = std::chrono::steady_clock::now();
            expect_error(writer.call("neura.net.tls.write", {id, bytes(std::string(16 * 1024 * 1024, 'x'))}),
                         host_error::timed_out, "non-reading TLS peer bounds legacy write");
            check(std::chrono::steady_clock::now() - started < std::chrono::seconds(2), "write deadline elapsed bound");
            expect_error(writer.call("neura.net.tls.write", {id, bytes("different buffer"), i64(budget)}, 2),
                         host_error::timed_out, "next write reuses the original error");
            expect_error(writer.call("neura.net.tls.write", {id, bytes("")}),
                         host_error::timed_out, "empty write reuses the original error");
            expect_error(writer.call("neura.net.tls.read", {id, i32(64), i64(budget)}),
                         host_error::timed_out, "read reuses the original error");
            expect_error(writer.call("neura.net.tls.shutdown_write", {id, i64(budget)}),
                         host_error::timed_out, "write shutdown reuses the original error");
            for (const auto* service : {"neura.net.tls.local_address", "neura.net.tls.peer_chain",
                                        "neura.net.tls.kernel_offload"}) {
                expect_error(writer.call(service, {id}), host_error::timed_out, service);
            }
            expect_ok(client.call("neura.net.tls.close", {connected.value.elements.at(0)}), "close client");
            expect_ok(server.call("neura.net.tls.close", {accepted.value.elements.at(0)}), "close server");
            expect_error(writer.call("neura.net.tls.write", {id, bytes("x")}),
                         host_error::invalid_input, "close released the terminal stream");
        }
    }
}

NEURA_TEST(host, tls_public_endpoints_verify_live_svid) {
    const LoopbackTlsKeys material;
    const auto client_key = material.dir / "client-key.pem";
    const auto request = material.dir / "client.csr";
    const auto certificate = material.dir / "client.pem";
    const auto extensions = material.dir / "client.ext";
    write_text_file(extensions, "basicConstraints=critical,CA:FALSE\nkeyUsage=critical,digitalSignature\n"
        "extendedKeyUsage=clientAuth,serverAuth\nsubjectAltName=URI:spiffe://example.test/service\nauthorityKeyIdentifier=keyid\n");
    const auto make_request = openssl_cli() + " req -newkey rsa:2048 -nodes -keyout '" + client_key + "' -out '" +
        request + "' -subj /CN=loopback-svid >/dev/null 2>&1";
    const auto sign = openssl_cli() + " x509 -req -in '" + request + "' -CA '" + material.certificate + "' -CAkey '" +
        material.key + "' -CAcreateserial -days 2 -extfile '" + extensions + "' -out '" + certificate +
        "' >/dev/null 2>&1";
    check(std::system(make_request.c_str()) == 0 && std::system(sign.c_str()) == 0, "generate live client SVID");
    const auto image = build_with_library(environment,
        environment.source_dir / "tests/stdlib/net-tls/loopback/direct-endpoints.nra");
    Host native_server(everything());
    Host nra_client(everything());
    auto listener = native_server.call("neura.net.listen", {text("127.0.0.1"), i32(0)});
    expect_ok(listener, "public client listener");
    auto port = native_server.call("neura.net.local_port", {listener.value});
    // The peer of each native endpoint is a VM that checks a certificate chain
    // before it answers, which takes seconds on a loaded runner: the native
    // side's waits grow with the suite's time-limit scale. The program's own
    // limits, and the write timeout checked below, stay as written.
    const auto scale = timeout_scale();
    HostCompletion accepted;
    std::jthread serving([&] {
        accepted = native_server.call("neura.net.tls.accept", {listener.value, text(material.certificate),
            text(material.key), tls_names({}), i64(3'000'000'000 * scale), i32(13), i32(13), text(material.certificate), boolean(false)}, 2);
        if (accepted.success) {
            const auto peer = accepted.value.elements.at(0);
            const auto got = native_server.call("neura.net.tls.read", {peer, i32(4), i64(2'000'000'000 * scale)});
            if (got.success && got.value.bytes == "ping") native_server.call("neura.net.tls.write", {peer, bytes("pong")});
        }
    });
    const auto address = "127.0.0.1:" + std::to_string(as_i32(port.value));
    const auto client_run = nvm::record(image, nvm::bind(image, nra_client.registry),
        std::vector<std::string>{"client", address, certificate, client_key, material.certificate});
    serving.join();
    check(client_run.outcome.completed && client_run.outcome.status == 0,
          "public client completed: " + client_run.outcome.message);
    expect_ok(accepted, "public client authenticated");
    check_equal(nra_client.output.contents(), std::string("pong\n"), "public connector round trip");
    const auto shutdown = std::ranges::find_if(client_run.entries, [](const auto& entry) {
        return entry.import == "neura.net.tls.shutdown_write";
    });
    check(shutdown != client_run.entries.end(), "public shutdown issued the host call");
    check_equal(as_i64(shutdown->arguments.at(1)), std::int64_t{3'000'000'000}, "shutdown uses the write timeout");
    native_server.call("neura.net.tls.close", {accepted.value.elements.at(0)});
    native_server.call("neura.net.close", {listener.value});

    // Reserve a free port, then let the public acceptor bind it. Retry only
    // ConnectionRefused while that separate VM starts, under one outer bound.
    Host native_client(everything());
    Host nra_server(everything());
    listener = native_client.call("neura.net.listen", {text("127.0.0.1"), i32(0)});
    port = native_client.call("neura.net.local_port", {listener.value});
    native_client.call("neura.net.close", {listener.value});
    nvm::RunResult server_run;
    const auto bound = "127.0.0.1:" + std::to_string(as_i32(port.value));
    std::jthread accepting([&] {
        server_run = nvm::run(image, nvm::bind(image, nra_server.registry),
            std::vector<std::string>{"server", bound, material.certificate, material.key, material.certificate});
    });
    HostCompletion connected;
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(3 * scale);
    do {
        connected = native_client.call("neura.net.tls.connect", {text("127.0.0.1"), port.value, i64(2'000'000'000 * scale),
            text("localhost"), tls_names({}), text(material.certificate), i32(13), i32(13),
            text(certificate), text(client_key), boolean(false)}, 2);
        if (connected.success || connected.value.bits != host_error::connection_refused) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    } while (std::chrono::steady_clock::now() < until);
    HostCompletion got;
    if (connected.success) {
        const auto peer = connected.value.elements.at(0);
        expect_ok(native_client.call("neura.net.tls.write", {peer, bytes("ping")}), "public acceptor write");
        got = native_client.call("neura.net.tls.read", {peer, i32(4), i64(2'000'000'000 * scale)});
    }
    accepting.join();
    expect_ok(connected, "connect to public acceptor");
    check(server_run.completed && server_run.status == 0, "public server completed: " + describe_trap(server_run, image));
    expect_ok(got, "public acceptor reply");
    check_equal(got.value.bytes, std::string("pong"), "public acceptor round trip");
    check_equal(nra_server.output.contents(), std::string("spiffe://example.test/service\n"), "live mTLS SVID verified");
}

NEURA_TEST(host, tls_material_checks_the_opened_file_target) {
    const LoopbackTlsKeys material;
    TemporaryDirectory allowed("tls-allowed");
    const auto link = allowed.path() / "ca.pem";
    fs::create_symlink(material.certificate, link);
    auto caps = everything();
    caps.fs_prefixes.push_back(allowed.path().string());
    Host restricted(caps);
    expect_error(restricted.call("neura.net.tls.connect", {text("127.0.0.1"), i32(9), i64(100'000'000),
        text("localhost"), tls_names({}), text(link.string())}), host_error::capability_denied,
        "opened symlink target is outside the permitted prefix");
    fs::remove(link);
    fs::copy_file(material.certificate, link);
    expect_error(restricted.call("neura.net.tls.connect", {text("127.0.0.1"), i32(9), i64(100'000'000),
        text("localhost"), tls_names({}), text(link.string())}), host_error::connection_refused,
        "opened regular CA file inside the permitted prefix is usable");
}

NEURA_TEST(host, tls_v2_requires_exact_versions_and_mutual_identity) {
    const LoopbackTlsKeys material;
    constexpr auto wait = 2'000'000'000LL;
    Host server(everything());
    Host client(everything());
    const auto listener = server.call("neura.net.listen", {text("127.0.0.1"), i32(0)});
    expect_ok(listener, "listen");
    const auto port = server.call("neura.net.local_port", {listener.value});
    const auto connect = [&](int version, bool mutual) {
        return client.call("neura.net.tls.connect", {text("127.0.0.1"), port.value, i64(wait), text("localhost"),
            tls_names({"h2"}), text(material.certificate), i32(version), i32(version),
            text(mutual ? material.certificate : ""), text(mutual ? material.key : ""), boolean(false)}, 2);
    };
    const auto accept = [&](std::int64_t timeout) {
        return server.call("neura.net.tls.accept", {listener.value, text(material.certificate), text(material.key),
            tls_names({"h2"}), i64(timeout), i32(13), i32(13), text(material.certificate), boolean(false)}, 2);
    };
    {
        HostCompletion accepted;
        std::jthread worker([&] { accepted = accept(wait); });
        const auto connected = connect(13, true);
        worker.join();
        expect_ok(connected, "verified mutual TLS client");
        expect_ok(accepted, "verified mutual TLS server");
        check_equal(accepted.value.elements.at(1).bytes, std::string("h2"), "server negotiated ALPN");
        const auto socket = connected.value.elements.at(0);
        const auto peer = accepted.value.elements.at(0);
        for (auto* host : {&client, &server}) {
            const auto chain = host->call("neura.net.tls.peer_chain", {host == &client ? socket : peer});
            expect_ok(chain, "verified peer DER chain");
            check(!chain.value.elements.empty(), "peer chain includes leaf");
            const auto& der = chain.value.elements.front().bytes;
            const auto* cursor = reinterpret_cast<const unsigned char*>(der.data());
            auto* parsed = d2i_X509(nullptr, &cursor, static_cast<long>(der.size()));
            check(parsed && cursor == reinterpret_cast<const unsigned char*>(der.data()) + der.size(),
                  "peer certificate is one complete DER X509 certificate");
            X509_free(parsed);
        }
        const auto local = client.call("neura.net.tls.local_address", {socket});
        expect_ok(local, "TLS socket local address");
        check_equal(local.value.elements.at(0).bytes, std::string("127.0.0.1"), "numeric loopback address");
        expect_error(client.call("neura.net.tls.kernel_offload", {socket}), host_error::unsupported,
                     "kernel offload without handshake opt-in");
        expect_ok(client.call("neura.net.tls.shutdown_write", {socket, i64(0)}), "send close_notify with default budget");
        const auto ended = server.call("neura.net.tls.read", {peer, i32(64), i64(wait)});
        expect_ok(ended, "orderly TLS shutdown");
        check(ended.value.bytes.empty(), "close_notify is an orderly end");
        expect_ok(server.call("neura.net.tls.close", {peer}), "server close");
        expect_ok(client.call("neura.net.tls.close", {socket}), "client close");
    }
    {
        HostCompletion accepted;
        std::jthread worker([&] { accepted = accept(wait); });
        const auto connected = connect(13, false);
        worker.join();
        expect_error(accepted, host_error::permission_denied, "required client certificate missing");
        if (connected.success) {
            const auto socket = connected.value.elements.at(0);
            expect_error(client.call("neura.net.tls.read", {socket, i32(64), i64(wait)}), host_error::connection_reset,
                         "client reads the fatal TLS alert");
            expect_ok(client.call("neura.net.tls.close", {socket}), "rejected client close");
        }
    }
    {
        HostCompletion accepted;
        std::jthread worker([&] { accepted = accept(wait); });
        const auto connected = connect(12, true);
        worker.join();
        expect_error(connected, host_error::connection_reset, "TLS 1.2 cannot connect to a TLS 1.3-only server");
        expect_error(accepted, host_error::connection_reset, "unsupported peer version");
    }
    expect_error(accept(30'000'000), host_error::timed_out, "accept waits for a peer up to the handshake deadline");
    expect_ok(server.call("neura.net.close", {listener.value}), "listener close");
    expect_error(connect(13, true), host_error::connection_refused, "closed port");
    expect_error(connect(11, true), host_error::invalid_input, "minimum version is TLS 1.2");
    auto only_net = everything();
    only_net.fs = false;
    Host restricted(only_net);
    expect_error(restricted.call("neura.net.tls.connect", {text("127.0.0.1"), port.value, i64(wait), text(""),
        tls_names({}), text(material.certificate)}), host_error::capability_denied, "explicit CA requires fs");
}

// The handshake deadline of a connection accepted with timeout zero.
NEURA_TEST(host, tls_accept_handshake_deadline_is_bounded_for_timeout_zero) {
    using nvm::tls_internal::accepted_handshake_deadline;
    using Point = std::chrono::steady_clock::time_point;
    const auto now = std::chrono::steady_clock::now();
    const auto accept_deadline = now + std::chrono::seconds(5);
    const auto bound = nvm::tls_internal::default_transfer_timeout;
    check(accepted_handshake_deadline(0, Point::max(), now, bound) == now + std::chrono::seconds(30),
          "timeout zero bounds the handshake by 30 seconds from the accept");
    check(accepted_handshake_deadline(5'000'000'000, accept_deadline, now, bound) == accept_deadline,
          "a positive timeout keeps the accept deadline for the handshake");
    const auto late = Point::max() - std::chrono::seconds(1);
    check(accepted_handshake_deadline(0, Point::max(), late, bound) == Point::max(),
          "the bound saturates at the end of the clock");
    check(nvm::tls_internal::accept_handshake_bound() == bound, "the provider uses the 30-second default");
}

// A silent TCP peer of an accept with timeout zero is cut off by the bound,
// shortened here to 200 ms; an unbounded handshake would leave the peer's
// read to time out at 1.5 seconds instead of seeing the close.
NEURA_TEST(host, tls_accept_default_bounds_a_stalled_handshake) {
    const LoopbackTlsKeys material;
    struct Bound {
        Bound() { nvm::tls_internal::set_accept_handshake_bound_for_testing(200'000'000); }
        ~Bound() { nvm::tls_internal::set_accept_handshake_bound_for_testing(0); }
    } bound;
    Host server(everything());
    Host silent(everything());
    const auto listener = server.call("neura.net.listen", {text("127.0.0.1"), i32(0)});
    expect_ok(listener, "listen");
    const auto port = server.call("neura.net.local_port", {listener.value});
    expect_ok(port, "port");
    const auto peer = silent.call("neura.net.connect", {text("127.0.0.1"), port.value, i64(1'000'000'000)});
    expect_ok(peer, "TCP peer connects without speaking TLS");
    HostCompletion accepted;
    const auto started = std::chrono::steady_clock::now();
    std::jthread worker([&] {
        accepted = server.call("neura.net.tls.accept", {listener.value, text(material.certificate), text(material.key),
            tls_names({}), i64(0)});
    });
    // Close at this outer bound even on a regression so the accept can finish.
    const auto ended = silent.call("neura.net.read", {peer.value, i32(1), i64(1'500'000'000)});
    const auto closed = silent.call("neura.net.close", {peer.value});
    worker.join();
    expect_ok(closed, "close silent peer");
    expect_ok(ended, "the handshake bound closed the socket");
    check(ended.value.bytes.empty(), "silent peer gets EOF after the bound");
    expect_error(accepted, host_error::timed_out, "TLS accept reports TimedOut");
    check(std::chrono::steady_clock::now() - started < std::chrono::milliseconds(1500), "the bound ends the wait early");
}

#endif

#endif

// Gap 34: the run that a clamped parallel item ends is recorded and replays.
// A trace of such a run holds the trap as its outcome; a replay under the same
// limit reproduces it. A trace recorded before the clamp of a run that did not
// pass its step limit is unchanged; one of a run whose item outlasted the
// limit (the only kind the clamp changes) ended in the item's trap or not at
// all, and would now differ in that outcome.
NEURA_TEST(host, a_run_ended_by_a_clamped_parallel_item_records_and_replays) {
    TemporaryDirectory dir("clamped-item");
    const auto source = dir.path() / "clamped.nra";
    write_text_file(source, R"(import Std.Program as program;
import Std.Concurrent.Parallel as parallel;

const spin = func(start: int) -> int {
    let total = start;
    while (true) {
        total = total + 1;
    }
    return total;
};

let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        let results = parallel.map([1], spin, parallel.limits(5000000, 1000000));
        return program.ExitCode.Ok;
    };
);
)");
    const auto image = build_with_library(environment, source);
    Host host(nvm::Capabilities{});
    const auto bindings = nvm::bind(image, host.registry);
    nvm::RunLimits limits;
    limits.max_steps = 4000;
    const std::vector<std::string> arguments;
    const auto recorded = nvm::record(image, bindings, arguments, limits);
    check(!recorded.outcome.completed && recorded.outcome.trap == nvm::TrapKind::StepLimit,
          "the recorded run ends on the step limit");
    check(recorded.trap.detail.rfind("4000 steps", 0) == 0 && recorded.trap.detail.find("(item") == std::string::npos,
          "with the run's text: " + recorded.trap.detail);
    const auto stored = nvm::read_trace(nvm::write_trace(recorded));
    check(stored.outcome == recorded.outcome, "the outcome survives the trace file");
    for (const std::uint8_t tier : {std::uint8_t{0}, std::uint8_t{2}}) {
        nvm::RunLimits again = limits;
        again.tier = tier;
        const auto replayed = nvm::replay(image, stored, arguments, again);
        check(replayed.matches, "tier " + std::to_string(tier) + ": the replay matches: " + replayed.difference);
        check(replayed.trace.outcome == recorded.outcome, "tier " + std::to_string(tier) + ": the same outcome");
        check_equal(replayed.trace.steps, recorded.steps, "tier " + std::to_string(tier) + ": the same steps");
    }
}

// Gap 35: a run ended by a clamped item's heap budget records and replays the
// same way.
NEURA_TEST(host, a_run_ended_by_a_clamped_parallel_items_heap_records_and_replays) {
    TemporaryDirectory dir("clamped-heap");
    const auto source = dir.path() / "clamped-heap.nra";
    write_text_file(source, R"(import Std.Program as program;
import Std.Concurrent.Parallel as parallel;

const build = func(count: int) -> int {
    let values: List<int> = new;
    for (let i = 0; i < count; i++) {
        values.append(i);
    }
    return values.length;
};

let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        let results = parallel.map([100000], build, parallel.limits(100000000, 100000000000));
        return program.ExitCode.Ok;
    };
);
)");
    const auto image = build_with_library(environment, source);
    Host host(nvm::Capabilities{});
    const auto bindings = nvm::bind(image, host.registry);
    nvm::RunLimits limits;
    limits.max_heap_cells = 1000;
    const std::vector<std::string> arguments;
    const auto recorded = nvm::record(image, bindings, arguments, limits);
    check(!recorded.outcome.completed && recorded.outcome.trap == nvm::TrapKind::HeapLimit,
          "the recorded run ends on the heap limit");
    check(recorded.trap.detail.rfind("a parallel item passed the cells the run had left of its 1000-cell limit", 0) == 0,
          "with the run's text: " + recorded.trap.detail);
    const auto stored = nvm::read_trace(nvm::write_trace(recorded));
    check(stored.outcome == recorded.outcome, "the outcome survives the trace file");
    for (const std::uint8_t tier : {std::uint8_t{0}, std::uint8_t{2}}) {
        nvm::RunLimits again = limits;
        again.tier = tier;
        const auto replayed = nvm::replay(image, stored, arguments, again);
        check(replayed.matches, "tier " + std::to_string(tier) + ": the replay matches: " + replayed.difference);
        check(replayed.trace.outcome == recorded.outcome, "tier " + std::to_string(tier) + ": the same outcome");
        check_equal(replayed.trace.steps, recorded.steps, "tier " + std::to_string(tier) + ": the same steps");
    }
}

NEURA_TEST(host, callback_argument_collection_keeps_only_references) {
    auto image = hello_model();
    auto callback = image.functions[0];
    callback.parameter_count = 3;
    callback.frame_types = {2, 3, 3}; // int32, text, text
    callback.result_type = 3;
    callback.blocks = {image.functions[0].blocks[1]};
    callback.blocks[0].exits[0].arguments[0] = {nvr::ValueKind::Slot, 3, 1};
    image.functions.push_back(std::move(callback));
    image.callbacks = {{"neura.test.callback", 1, 1}};
    image = nvr::load(nvr::encode(image));

    nvm::RunLimits limits;
    // Four cells for "hi" and the entry's argument array, six for the
    // second callback's two texts. Its last argument forces collection.
    limits.max_heap_cells = 10;
    const std::vector<std::string> arguments;
    nvm::Execution execution(image, arguments, limits);
    check(execution.advance().kind == nvm::Event::Kind::HostRequest, "the caller waits for the host");
    const auto answer = [](const nvm::HostRequest&) { return HostCompletion::ok(); };
    const auto first = execution.invoke_callback("neura.test.callback", 1, {{}, {0, "a"}, {0, "b"}}, answer);
    check(first && first->bytes == "a", "the first callback returns its first text");
    // The integer happens to equal a now-dead text handle. Only "c"
    // should survive while the next text is copied into the heap.
    const auto number = execution.heap_entry_widths().back().handle;
    const auto second = execution.invoke_callback("neura.test.callback", 1, {{number, {}}, {0, "c"}, {0, "def"}}, answer);
    check(second && second->bytes == "c", "the second callback preserves text but not an integer alias");
    check(execution.collections() > 0, "copying the callback arguments collected");
    execution.complete(HostCompletion::ok());
    check(execution.advance().kind == nvm::Event::Kind::Completed, "the caller resumes after both callbacks");
}

// A host that passes a step budget to invoke_callback limits the callback
// only: once it returns, the outer run's limit is the one it had before. The
// budget is exactly the callback's steps, so the outer run's next step would
// pass a limit left at the callback's ceiling.
NEURA_TEST(host, budgeted_callback_restores_the_outer_step_limit) {
    auto image = hello_model();
    image.constants.push_back({3, {'n', 'e', 's', 't', 'e', 'd'}});
    image.constants.push_back({2, {37, 0, 0, 0}});
    auto callback = image.functions[0];
    callback.parameter_count = 0;
    callback.blocks[0].exits[0].arguments[0].index = 2;
    callback.blocks[1].exits[0].arguments[0].index = 3;
    image.functions.push_back(std::move(callback));
    image.callbacks = {{"neura.test.callback", 1, 1}};
    image = nvr::load(nvr::encode(image));
    const std::vector<std::string> arguments;
    const auto answer = [](const nvm::HostRequest&) { return nvm::HostCompletion::ok(); };
    const auto run = [&](std::optional<std::uint64_t> budget, std::uint64_t& spent) {
        nvm::Execution execution(image, arguments);
        const auto request = execution.advance();
        check(request.kind == nvm::Event::Kind::HostRequest, "the outer run waits for its host request");
        const auto before = execution.steps();
        const auto result = execution.invoke_callback("neura.test.callback", 1, {}, answer, budget);
        check(result && result->bits == 37, "the callback returns within its budget");
        spent = execution.steps() - before;
        execution.complete(nvm::HostCompletion::ok());
        return execution.advance();
    };
    std::uint64_t spent = 0;
    const auto unbudgeted = run(std::nullopt, spent);
    check(unbudgeted.kind == nvm::Event::Kind::Completed, "the run completes without a budget");
    check(spent > 0, "the callback takes steps");
    std::uint64_t again = 0;
    const auto budgeted = run(spent, again);
    check_equal(again, spent, "the budgeted callback takes the same steps");
    check(budgeted.kind == nvm::Event::Kind::Completed,
          "the outer run continues past the callback's budget: " + std::string(nvm::describe(budgeted.trap.kind)));
}


// The server's first render links only to the paths that Std.Ui.Routing and
// ui.mjs accept: a control character, which a browser strips, cannot turn a
// path into a scheme-relative link.
NEURA_TEST(host, rendered_links_follow_the_route_path_rule) {
    for (const std::string_view path : {"/", "/parts/7", "/items/a%2Fb?tab=stock", "/a//b", "/a\\b"})
        check(server::valid_route_path(path), "accepted: " + std::string(path));
    const std::string long_path = "/" + std::string(8192, 'a');
    for (const std::string_view path : {std::string_view(""), std::string_view("parts"), std::string_view("//evil.example"),
                                        std::string_view("/\\evil.example"), std::string_view("/\t/evil.example"),
                                        std::string_view("/\r\n/evil.example"), std::string_view("/a\x7f"),
                                        std::string_view("/a\0b", 4), std::string_view(long_path)})
        check(!server::valid_route_path(path), "refused: " + std::string(path.substr(0, 20)));
    check(server::valid_route_path(std::string_view(long_path).substr(0, 8192)), "8 KiB is accepted");
}

// Log redaction remembers the authorization headers, the host's session
// cookies and the listed cookies, not other cookies; its search is linear.
NEURA_TEST(host, credential_headers_remember_only_credentials) {
    using nvm::CredentialHeaders;
    const nvm::HeaderPairs headers{{"cookie", "app=/admin/delete; listed=listed-value-1; neura_session=legacy-value-1"},
                                   {"authorization", "Bearer bearer-value-1"},
                                   {"x-api-key", "api-key-value-1"}};
    CredentialHeaders credentials({"listed"});
    credentials.collect_request(headers);
    check_equal(credentials.redact("app=/admin/delete listed-value-1 legacy-value-1 bearer-value-1 api-key-value-1"),
                std::string("app=/admin/delete [redacted] [redacted] [redacted] [redacted]"),
                "only credentials are replaced");
    // A value cut at the end of a cut text is replaced too.
    check_equal(credentials.redact("x bearer-va", true), std::string("x [redacted]"), "a cut credential");
    check_equal(credentials.redact("x bearer-va", false), std::string("x bearer-va"), "an uncut text");
    // A trace counts every cookie.
    CredentialHeaders every({}, CredentialHeaders::Cookies::Every);
    every.collect_request(headers);
    check(every.mentions("/admin/delete"), "a trace counts every cookie");
    // A flood of junk values cannot push out the Bearer value or the
    // session cookie: they are collected first.
    nvm::HeaderPairs flood;
    std::string cookies;
    for (int i = 0; i < 1000; ++i) {
        auto number = std::to_string(i);
        number.insert(0, 4 - number.size(), '0');
        cookies += "listed=junk-value-" + number + "; ";
    }
    flood.emplace_back("cookie", cookies + "neura_session=legacy-value-2");
    flood.emplace_back("authorization", "Bearer bearer-value-2");
    CredentialHeaders flooded({"listed"});
    flooded.collect_request(flood);
    check(flooded.overflowed(), "the flood passes the bound");
    check_equal(flooded.redact("bearer-value-2 legacy-value-2 junk-value-0999 junk-value-0000"),
                std::string("[redacted] [redacted] junk-value-0999 [redacted]"), "the first values stay remembered");
    // The worst case of a naive search: a long value of one repeated byte
    // with a different last byte, over a text of that byte.
    CredentialHeaders slow({"listed"});
    const auto value = std::string(60000, 'a') + "b";
    slow.collect("cookie", "listed=" + value);
    const auto text = std::string(16384, 'a');
    const auto started = std::chrono::steady_clock::now();
    for (int i = 0; i < 100; ++i) check(slow.redact(text) == text, "no occurrence");
    check(slow.redact(text, true) == "[redacted]", "the cut text is the start of the value");
    check(std::chrono::steady_clock::now() - started < std::chrono::seconds(2), "the search is linear");
}

// Each header and each of the host's cookies by itself, so that one that
// leaves its list is noticed. The part of a value that is the credential is
// remembered, and a trace replaces the values of exactly these headers.
NEURA_TEST(host, credential_headers_know_every_name) {
    using nvm::CredentialHeaders;
    struct Row {
        std::string_view name, value;
    };
    static constexpr std::string_view secret = "secret-value-1";
    static constexpr Row rows[] = {
        {"authorization", "Bearer secret-value-1"},
        {"proxy-authorization", "Basic secret-value-1"},
        {"cookie", "other=x; __Host-neura_session=secret-value-1"},
        {"cookie", "other=x; neura_session_dev=secret-value-1"},
        {"cookie", "other=x; neura_session=secret-value-1; last=x"},
        {"set-cookie", "neura_session_dev=secret-value-1; Path=/"},
        {"x-api-key", "secret-value-1"},
        {"x-auth-token", "secret-value-1"},
        {"x-csrf-token", "secret-value-1"},
    };
    for (const auto& [name, value] : rows) {
        const auto label = std::string(name) + ": " + std::string(value);
        check(CredentialHeaders::field(name), label + ": a trace replaces it");
        CredentialHeaders credentials;
        credentials.collect_request(nvm::HeaderPairs{{std::string(name), std::string(value)}});
        check_equal(credentials.redact("<" + std::string(secret) + ">"), std::string("<[redacted]>"), label);
    }
    for (const std::string_view name : {"accept", "host", "x-request-id", "authorization-info", "cookies"}) {
        check(!CredentialHeaders::field(name), std::string(name) + " stays in a trace");
        CredentialHeaders credentials;
        credentials.collect_request(nvm::HeaderPairs{{std::string(name), std::string(secret)}});
        check(credentials.empty(), std::string(name) + " is no credential");
    }
}

// A forked worker copies the pages it writes, so the state of a service is in one.
template <std::size_t size> void check_states_in_one_page() {
    struct State {
        std::array<char, size> bytes;
    };
    std::vector<std::shared_ptr<State>> states;
    std::vector<std::unique_ptr<char[]>> between;
    for (std::size_t i = 0; i < 1024; ++i) {
        states.push_back(nvm::provider::make_service_state<State>());
        between.push_back(std::make_unique<char[]>(1 + i * 7 % 96));
    }
    for (const auto& state : states) {
        // Its reference counts lie before it in the same block.
        const auto at = reinterpret_cast<std::uintptr_t>(state.get());
        check((at - 1) / 4096 == (at + size - 1) / 4096,
              "a state of " + std::to_string(size) + " bytes and its counts are in one page");
    }
}

NEURA_TEST(host, the_state_of_a_service_never_lies_across_two_pages) {
    // With the counts, 48 bytes make a block of a power of two and the others
    // do not: their alignment has to be rounded up.
    check_states_in_one_page<40>();
    check_states_in_one_page<48>();
    check_states_in_one_page<100>();
}

} // namespace
} // namespace neura::testing
