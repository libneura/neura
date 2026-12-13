#include "nvm/tls_material.hpp"

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#ifdef __linux__
#include <cstdarg>
#endif
#ifndef _WIN32
#include <sys/stat.h>
#endif

using namespace neura;
using namespace neura::nvm;
using namespace neura::nvm::provider;
namespace fs = std::filesystem;

#ifdef __linux__
namespace {
// Opens of a FIFO for reading, which would block a load, and of regular files
// for reading through openat, which shows that the wrapper sees the load's open.
int fifo_reads = 0;
int file_reads_at = 0;
void count_fifo(int opened, int flags) {
    struct stat info{};
    if (opened >= 0 && (flags & O_PATH) == 0 && ::fstat(opened, &info) == 0 && S_ISFIFO(info.st_mode)) ++fifo_reads;
}
int mode_of(int flags, std::va_list arguments) {
    return (flags & O_CREAT) || (flags & O_TMPFILE) == O_TMPFILE ? va_arg(arguments, int) : 0;
}
} // namespace
extern "C" int __real_open(const char* name, int flags, ...);
extern "C" int __wrap_open(const char* name, int flags, ...) {
    std::va_list arguments;
    va_start(arguments, flags);
    const int mode = mode_of(flags, arguments);
    va_end(arguments);
    const int opened = __real_open(name, flags, mode);
    count_fifo(opened, flags);
    return opened;
}
extern "C" int __real_openat(int directory, const char* name, int flags, ...);
extern "C" int __wrap_openat(int directory, const char* name, int flags, ...) {
    std::va_list arguments;
    va_start(arguments, flags);
    const int mode = mode_of(flags, arguments);
    va_end(arguments);
    const int opened = __real_openat(directory, name, flags, mode);
    count_fifo(opened, flags);
    struct stat info{};
    if (opened >= 0 && (flags & O_PATH) == 0 && ::fstat(opened, &info) == 0 && S_ISREG(info.st_mode)) ++file_reads_at;
    return opened;
}
#endif

std::string path_text(const fs::path& path) {
    const auto bytes = path.generic_u8string();
    return {bytes.begin(), bytes.end()};
}

// Key material is overwritten on the way out: the cleansing helpers leave a string empty with its buffer zeroed,
// the scope guard does so however the scope ends, a growing string's old buffer is zeroed before it is freed, and
// a key file larger than the read buffer still arrives whole.
void check_cleansing(const fs::path& directory, const Capabilities& capabilities) {
    std::string key(64, 'k');
    const auto* storage = key.data();
    const auto capacity = key.capacity();
    tls_material::cleanse(key);
    assert(key.empty() && key.data() == storage && key.capacity() == capacity);
    for (std::size_t i = 0; i < 64; ++i) assert(storage[i] == '\0');

    std::string guarded(100, 'g');
    const auto* held = guarded.data();
    try {
        const tls_material::Cleansed scrub(guarded);
        throw 1; // An error path leaves the scope too.
    } catch (int) {}
    assert(guarded.empty());
    for (std::size_t i = 0; i < 100; ++i) assert(held[i] == '\0');

    char raw[32];
    std::fill(std::begin(raw), std::end(raw), 'r');
    { const tls_material::Cleansed scrub(raw, sizeof raw); }
    for (const char c : raw) assert(c == '\0');

    std::string growing;
    std::string expected;
    for (int round = 0; round < 64; ++round) {
        const std::string chunk(1000, static_cast<char>('a' + round % 26));
        tls_material::append_cleansing(growing, chunk.data(), chunk.size());
        expected += chunk;
    }
    assert(growing == expected);

    const auto large = directory / "large-key.pem";
    {
        std::ofstream stream(large, std::ios::binary);
        stream << expected;
        assert(stream.good());
    }
    auto path = path_text(large);
    assert(tls_material::read(capabilities, {}, path) == 0 && path == expected);
}

int main() {
    const auto root = fs::canonical(fs::temp_directory_path()) / platform::unique_name("neura-tls-material-");
    struct Cleanup {
        fs::path path;
        ~Cleanup() { std::error_code error; fs::remove_all(path, error); }
    } cleanup{root};
    assert(fs::create_directory(root));
    const auto allowed = root / "allowed";
    assert(fs::create_directory(allowed));
    const auto fixture = allowed / "material.pem";
    const auto outside = root / "outside.pem";
    constexpr std::string_view material = "credential fixture\n";
    for (const auto& file : {fixture, outside}) {
        std::ofstream stream(file, std::ios::binary);
        stream << material;
        assert(stream.good());
    }

    Capabilities capabilities;
    capabilities.fs = true;
    const auto prefix = resolve_path(path_text(allowed), true);
    assert(!prefix.error);
    const std::vector<ResolvedPath> prefixes{prefix};
    check_cleansing(root, capabilities);

    auto path = path_text(fixture);
    assert(tls_material::read(capabilities, {}, path) == 0 && path == material);
    path = path_text(fixture);
    assert(tls_material::read(capabilities, prefixes, path) == 0 && path == material);
    path = path_text(outside);
    assert(tls_material::read(capabilities, prefixes, path) == host_error::capability_denied);
#ifdef _WIN32
    // Independently check the opened-object guard using a harmless file.
    std::error_code error;
    const auto opened = platform::open_no_follow(outside, platform::OpenAccess::read,
        platform::OpenDisposition::open_existing, error);
    assert(opened);
    assert(tls_material::opened_path_error(opened.get(), prefixes) == host_error::capability_denied);
#else
    // A FIFO outside the prefix is refused by the resolution; one inside, or
    // with no prefixes, by its kind. None is opened.
    const auto fifo = root / "outside.fifo";
    assert(::mkfifo(fifo.c_str(), 0600) == 0);
    path = path_text(fifo);
    assert(tls_material::read(capabilities, prefixes, path) == host_error::capability_denied);
    const auto inside_fifo = allowed / "inside.fifo";
    assert(::mkfifo(inside_fifo.c_str(), 0600) == 0);
    for (const auto* granted : {&prefixes, static_cast<const std::vector<ResolvedPath>*>(nullptr)}) {
        path = path_text(inside_fifo);
        assert(tls_material::read(capabilities, granted ? *granted : std::vector<ResolvedPath>{}, path) ==
               host_error::invalid_input);
    }

    // A link inside the prefix that leads inside loads its target; one that
    // leads outside is refused.
    const auto symlink = allowed / "link.pem";
    fs::create_symlink(fixture.filename(), symlink);
    path = path_text(symlink);
    assert(tls_material::read(capabilities, prefixes, path) == 0 && path == material);
    const auto outside_link = allowed / "outside-link.pem";
    fs::create_symlink(outside, outside_link);
    path = path_text(outside_link);
    assert(tls_material::read(capabilities, prefixes, path) == host_error::capability_denied);

    // A directory inside the prefix swapped for a link to an outside one, or
    // the file itself swapped for a link, after the path was checked and
    // before it is used: the load walks from the checked directory without
    // following a link, so it is refused, and the outside FIFO is never
    // opened nor the outside file read.
    const auto directory = allowed / "sub";
    assert(fs::create_directory(directory));
    {
        std::ofstream stream(directory / "credential.pem", std::ios::binary);
        stream << material;
    }
    const auto fifo_directory = root / "elsewhere-fifo";
    const auto file_directory = root / "elsewhere-file";
    assert(fs::create_directory(fifo_directory) && fs::create_directory(file_directory));
    assert(::mkfifo((fifo_directory / "credential.pem").c_str(), 0600) == 0);
    {
        std::ofstream stream(file_directory / "credential.pem", std::ios::binary);
        stream << "OUTSIDE";
    }
    for (const bool last : {false, true}) {
        for (const auto& target : {fifo_directory, file_directory}) {
            path = path_text(directory / "credential.pem");
            bool swapped = false;
            fs_checked_hook = [&](const std::string&) {
                if (swapped) return;
                swapped = true;
                if (last) {
                    fs::rename(directory / "credential.pem", directory / "checked.pem");
                    fs::create_symlink(target / "credential.pem", directory / "credential.pem");
                } else {
                    fs::rename(directory, fs::path(directory) += ".checked");
                    fs::create_directory_symlink(target, directory);
                }
            };
#ifdef __linux__
            fifo_reads = 0;
#endif
            const auto result = tls_material::read(capabilities, prefixes, path);
            fs_checked_hook = nullptr;
            assert(swapped && result == host_error::capability_denied && path != "OUTSIDE");
#ifdef __linux__
            assert(fifo_reads == 0);
#endif
            if (last) {
                fs::remove(directory / "credential.pem");
                fs::rename(directory / "checked.pem", directory / "credential.pem");
            } else {
                fs::remove(directory);
                fs::rename(fs::path(directory) += ".checked", directory);
            }
        }
    }
    // The unchanged path still loads, and the wrapper sees its open, so the
    // FIFO counts above are not vacuous.
    path = path_text(directory / "credential.pem");
#ifdef __linux__
    file_reads_at = 0;
#endif
    assert(tls_material::read(capabilities, prefixes, path) == 0 && path == material);
#ifdef __linux__
    assert(file_reads_at == 1);
#endif
#endif
#ifdef _WIN32
    // Junctions (mount points), which any user can make, unlike symbolic links. read follows each one to its
    // target before it checks the prefixes, so where the junction leads decides, not where it is: one inside
    // the prefix that leads outside is refused, and one outside that leads inside loads.
    const auto junction = [](const fs::path& link, const fs::path& target) {
        const auto command = "mklink /J \"" + link.string() + "\" \"" + target.string() + "\" > NUL";
        assert(std::system(command.c_str()) == 0);
        const auto attributes = ::GetFileAttributesW(link.c_str());
        assert(attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT));
    };
    const auto inside_target = allowed / "junction-target";
    const auto outside_target = root / "junction-outside";
    for (const auto& directory : {inside_target, outside_target}) {
        assert(fs::create_directory(directory));
        std::ofstream stream(directory / "credential.pem", std::ios::binary);
        stream << material;
        assert(stream.good());
    }
    const auto inside_to_inside = allowed / "junction-in";
    const auto inside_to_outside = allowed / "junction-out";
    const auto outside_to_inside = root / "junction-to-allowed";
    junction(inside_to_inside, inside_target);
    junction(inside_to_outside, outside_target);
    junction(outside_to_inside, inside_target);
    // Each case counts once it has passed; the count is printed at the end, so a run's log shows that the cases ran.
    int junction_cases = 0;
    path = path_text(inside_to_inside / "credential.pem");
    assert(tls_material::read(capabilities, prefixes, path) == 0 && path == material);
    ++junction_cases;
    path = path_text(inside_to_outside / "credential.pem");
    assert(tls_material::read(capabilities, prefixes, path) == host_error::capability_denied);
    ++junction_cases;
    path = path_text(outside_to_inside / "credential.pem");
    assert(tls_material::read(capabilities, prefixes, path) == 0 && path == material);
    ++junction_cases;
    // Without prefixes every junction is followed.
    path = path_text(inside_to_outside / "credential.pem");
    assert(tls_material::read(capabilities, {}, path) == 0 && path == material);
    ++junction_cases;
    // Removing a junction removes the link, not its target's files.
    for (const auto& link : {inside_to_inside, inside_to_outside, outside_to_inside}) {
        assert(::RemoveDirectoryW(link.c_str()) != 0);
    }
    assert(fs::exists(outside_target / "credential.pem"));

    int forbidden_cases = 0;
    for (const char* forbidden : {R"(\\example.invalid\credentials\root.pem)", "//example.invalid/credentials/root.pem",
                                  R"(\\.\NUL)", R"(\\?\C:\root.pem)", "NUL.pem"}) {
        path = forbidden;
        assert(tls_material::read(capabilities, {}, path) == host_error::invalid_input);
        assert(tls_material::read(capabilities, prefixes, path) == host_error::invalid_input);
        ++forbidden_cases;
    }
    std::printf("tls-material: %d junction cases and %d forbidden Windows paths passed\n", junction_cases,
                forbidden_cases);
#endif
}
