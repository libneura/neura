// Publish executable mappings, never staging buffers. Each load contains
// one entry unit. The trampoline is separate so samples there aren't
// attributed to the entry that happened to allocate it.
#include "jit/tier3_native.hpp"
#include "nvm/tier3.hpp"

#if defined(__linux__) && defined(__x86_64__)
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <elf.h>
#include <fcntl.h>
#include <mutex>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace neura::jit::native {
namespace {

// Linux perf jitdump v1, CLOCK_MONOTONIC (perf record -k 1).
struct Header {
    std::uint32_t magic, version, bytes, machine, reserved, pid;
    std::uint64_t time, flags;
};
struct Load {
    std::uint32_t id, bytes;
    std::uint64_t time;
    std::uint32_t pid, tid;
    std::uint64_t vma, address, size, index;
};
static_assert(sizeof(Header) == 40 && sizeof(Load) == 56);

std::uint64_t timestamp() {
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return static_cast<std::uint64_t>(t.tv_sec) * 1'000'000'000 + t.tv_nsec;
}

bool append(int fd, const void* data, std::size_t length) {
    auto* bytes = static_cast<const char*>(data);
    while (length) {
        const auto count = write(fd, bytes, length);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return false;
        bytes += count;
        length -= count;
    }
    return true;
}

struct Profile {
    std::mutex mutex;
    std::uint32_t pid = 0;
    std::uint64_t index = 0;
    int map = -1, dump = -1;
    void* marker = MAP_FAILED;
    std::size_t page = 0;

    void close_files() {
        if (marker != MAP_FAILED) munmap(marker, page);
        marker = MAP_FAILED;
        if (map >= 0) close(map);
        if (dump >= 0) close(dump);
        map = dump = -1;
    }
    ~Profile() { close_files(); }

    void start(std::uint32_t process, bool with_dump) {
        close_files();
        pid = process;
        index = 0;
        char path[64];
        constexpr int flags = O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW;
        std::snprintf(path, sizeof path, "/tmp/perf-%u.map", pid);
        map = open(path, flags, 0600);
        if (map < 0) std::perror("tier 3 perf map");
        if (!with_dump) return;
        std::snprintf(path, sizeof path, "jit-%u.dump", pid);
        dump = open(path, flags, 0600);
        if (dump < 0) {
            std::perror("tier 3 jitdump");
            return;
        }
        const Header header{0x4a695444, 1, sizeof(Header), EM_X86_64, 0, pid, timestamp(), 0};
        if (!append(dump, &header, sizeof header)) {
            std::perror("tier 3 jitdump header");
            close(dump);
            dump = -1;
            return;
        }
        page = static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
        marker = mmap(nullptr, page, PROT_READ | PROT_EXEC, MAP_PRIVATE, dump, 0);
        if (marker == MAP_FAILED) std::perror("tier 3 jitdump marker");
    }

    void load(const std::uint8_t* address, std::uint32_t size, const char* name) {
        if (!size) return;
        const auto pc = reinterpret_cast<std::uintptr_t>(address);
        if (map >= 0) {
            char line[256];
            const auto n = std::snprintf(line, sizeof line, "%llx %x %s\n", static_cast<unsigned long long>(pc),
                                         size, name);
            if (n <= 0 || static_cast<std::size_t>(n) >= sizeof line || !append(map, line, n)) {
                std::perror("tier 3 perf map write");
                close(map);
                map = -1;
            }
        }
        if (dump < 0) return;
        const auto length = std::strlen(name) + 1;
        const Load record{0, static_cast<std::uint32_t>(sizeof(Load) + length + size), timestamp(), pid,
                          static_cast<std::uint32_t>(syscall(SYS_gettid)), pc, pc, size, ++index};
        if (!append(dump, &record, sizeof record) || !append(dump, name, length) || !append(dump, address, size)) {
            std::perror("tier 3 jitdump write");
            close(dump);
            dump = -1;
        }
    }
};

} // namespace

void profile(const nvm::tier3::Function& ir, std::uint32_t entry, const char* kind,
             const std::uint8_t* address, const Code& code) noexcept {
    const auto* mode = std::getenv("NEURA_TIER3_PERF");
    if (!mode || (std::strcmp(mode, "map") && std::strcmp(mode, "dump"))) return;
    static Profile files;
    const std::lock_guard lock(files.mutex);
    const auto pid = static_cast<std::uint32_t>(getpid());
    if (files.pid != pid) files.start(pid, std::strcmp(mode, "dump") == 0);
    char name[160];
    std::snprintf(name, sizeof name, "neura.t3.f%u.p%u.v%u.%s%u", ir.function, ir.region->program_id,
                  static_cast<unsigned>(ir.variant), kind, entry);
    const auto size = static_cast<std::uint32_t>(code.bytes.size());
    files.load(address, code.trampoline ? code.trampoline : size, name);
    if (code.trampoline) files.load(address + code.trampoline, size - code.trampoline, "neura.t3.trampoline");
}
} // namespace neura::jit::native
#else
namespace neura::jit::native {
void profile(const nvm::tier3::Function&, std::uint32_t, const char*, const std::uint8_t*, const Code&) noexcept {}
}
#endif
