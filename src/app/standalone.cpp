// The standalone package launcher has no SDK or shell dependency. Verify
// the payload before materializing it. The extracted runner verifies both
// manifests and all bundle files again before starting the server.
#include "app/standalone.hpp"
#include "platform/dirs.hpp"
#include "platform/file.hpp"
#include "platform/process.hpp"
#include "platform/text.hpp"
#include "util/sha256.hpp"

#include <algorithm>
#include <atomic>
#include <csignal>
#include <fstream>
#include <iostream>

namespace {
namespace fs = std::filesystem;
using namespace neura;
using namespace neura::app::standalone;

class PrivateDirectory {
public:
    PrivateDirectory() {
        std::error_code error;
        const auto parent = platform::temp_directory(error);
        if (error) throw std::system_error(error, "cannot locate the temporary directory");
        root = fs::absolute(parent / platform::unique_name("neura-app-"));
        if (!platform::make_private_directory(root, error))
            throw std::system_error(error, "cannot create the private application directory");
    }

    ~PrivateDirectory() {
        std::error_code error;
        platform::remove_tree(root, error);
    }

    fs::path root;
};

std::string payload() {
    const auto self = platform::executable_path();
    std::ifstream file(self, std::ios::binary | std::ios::ate);
    file.exceptions(std::ios::failbit | std::ios::badbit);
    const auto length = static_cast<std::uint64_t>(file.tellg());
    if (length < footer) throw std::runtime_error("missing standalone package");
    file.seekg(-static_cast<std::streamoff>(footer), std::ios::end);
    std::string trailer(footer, '\0');
    file.read(trailer.data(), static_cast<std::streamsize>(footer));
    std::string_view fields(trailer);
    const auto size = size_of(fields);
    const auto digest = take(fields, 64);
    if (fields != magic || size > length - footer || size > std::string{}.max_size())
        throw std::runtime_error("invalid standalone package footer");
    file.seekg(static_cast<std::streamoff>(length - footer - size));
    std::string data(static_cast<std::size_t>(size), '\0');
    file.read(data.data(), static_cast<std::streamsize>(size));
    if (util::sha256_hex(data) != digest) throw std::runtime_error("standalone package SHA-256 mismatch");
    return data;
}

bool safe_name(std::string_view name) {
    if (!platform::is_valid_utf8(name) || name.find_first_of("\\:*?\"<>|") != std::string_view::npos ||
        std::ranges::any_of(name, [](unsigned char c) { return c < 32 || c == 127; }))
        return false;
    if (!name.starts_with("bundle/") && !name.starts_with("bin/") && !name.starts_with("lib/neura/")) return false;
    for (;;) {
        const auto slash = name.find('/');
        const auto part = name.substr(0, slash);
        if (part.empty() || part.ends_with('.') || part.ends_with(' ')) return false;
        if (slash == std::string_view::npos) return true;
        name.remove_prefix(slash + 1);
    }
}

void extract(const fs::path& root) {
    const auto data = payload();
    std::string_view remaining(data);
    std::string_view previous;
    while (!remaining.empty()) {
        const auto name = take(remaining, size_of(remaining));
        const auto bytes = take(remaining, size_of(remaining));
        if (previous >= name || !safe_name(name)) throw std::runtime_error("invalid standalone package file name");
        previous = name;
        const auto path = root / platform::path_from_utf8(name);
        fs::create_directories(path.parent_path());
        std::error_code error;
        if (!platform::write_new_file(path, bytes, error)) throw std::system_error(error, "cannot extract application file");
#ifndef _WIN32
        if (name == "bin/neura-run" || name == "bin/neura-server-host") fs::permissions(path, fs::perms::owner_all);
#endif
    }
}

#ifndef _WIN32
// A signal handler sets these on whichever thread takes the signal, and
// another thread reads them. An atomic without a lock is safe in a handler.
std::atomic<int> requested{0};
std::atomic<int> reload{0};
static_assert(std::atomic<int>::is_always_lock_free);
void on_signal(int signal) {
    if (signal == SIGHUP) reload.store(1, std::memory_order_relaxed);
    else requested.store(signal, std::memory_order_relaxed);
}
#endif

int run(const std::vector<std::string>& arguments) {
#ifdef _WIN32
    platform::ignore_console_events();
#else
    std::signal(SIGTERM, on_signal);
    std::signal(SIGINT, on_signal);
    std::signal(SIGHUP, on_signal);
#endif
    const PrivateDirectory directory;
    extract(directory.root);
    platform::Spawn spawn;
    spawn.program = directory.root / "bin" / ("neura-run" + std::string(platform::executable_suffix()));
    spawn.arguments = {platform::native_utf8_path(spawn.program), "run", platform::native_utf8_path(directory.root / "bundle"), "--"};
    spawn.arguments.insert(spawn.arguments.end(), arguments.begin(), arguments.end());
    spawn.job = platform::JobMode::kill_on_close;
    auto child = platform::Process::start(spawn);
#ifdef _WIN32
    return child.wait()->shell_status();
#else
    while (!requested.load(std::memory_order_relaxed)) {
        if (const auto status = child.wait(std::chrono::milliseconds(100))) return status->shell_status();
        if (reload.load(std::memory_order_relaxed)) {
            reload.store(0, std::memory_order_relaxed);
            // The host reloads its TLS files and continues serving.
            child.terminate(SIGHUP);
        }
    }
    // The host owns the configured drain timeout and worker cleanup.
    // A shorter launcher deadline would abort requests during a drain.
    child.terminate(requested.load(std::memory_order_relaxed));
    return child.wait()->shell_status();
#endif
}

} // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
#else
int main(int argc, char** argv) {
#endif
    try {
        std::vector<std::string> arguments;
        for (int i = 1; i < argc; ++i) {
#ifdef _WIN32
            arguments.push_back(neura::platform::to_utf8(argv[i]));
#else
            arguments.emplace_back(argv[i]);
#endif
        }
        return run(arguments);
    } catch (const std::exception& error) {
        std::cerr << "neura standalone: " << error.what() << '\n';
        return 1;
    }
}
