#include "server/huge_segments.hpp"

#ifdef __linux__
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <link.h>
#include <string>
#include <string_view>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <vector>

namespace neura::server {
namespace {

// Whether this build runs under a sanitizer, whose reports find a function
// by the file that maps its address.
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
constexpr bool sanitized_build = true;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) || __has_feature(memory_sanitizer)
constexpr bool sanitized_build = true;
#else
constexpr bool sanitized_build = false;
#endif
#else
constexpr bool sanitized_build = false;
#endif

bool single_threaded() {
    DIR* tasks = ::opendir("/proc/self/task");
    if (tasks == nullptr) return false;
    int count = 0;
    while (const dirent* entry = ::readdir(tasks)) {
        if (entry->d_name[0] != '.') ++count;
    }
    ::closedir(tasks);
    return count == 1;
}

// A loaded segment that nothing writes: code, or constants that need no
// relocation. Relocated constants are in a writable segment.
struct FixedSegment {
    std::uintptr_t start;
    std::uintptr_t end;
    bool code;
};

int add_fixed_segments(dl_phdr_info* info, std::size_t, void* data) {
    for (int i = 0; i < info->dlpi_phnum; ++i) {
        const auto& header = info->dlpi_phdr[i];
        if (header.p_type != PT_LOAD || (header.p_flags & PF_W) != 0 || (header.p_flags & PF_R) == 0) continue;
        // The file's start without code: the tables that the dynamic loader
        // has read by now, and no worker reads often.
        if (header.p_offset == 0 && (header.p_flags & PF_X) == 0) continue;
        const auto start = static_cast<std::uintptr_t>(info->dlpi_addr) + header.p_vaddr;
        static_cast<std::vector<FixedSegment>*>(data)->push_back({start, start + header.p_memsz, (header.p_flags & PF_X) != 0});
    }
    return 0;
}

// Replaces the 2 MiB pages within the segment with anonymous huge pages at
// the same address, with the same contents and protection. Leaves the
// segment as it was when a step fails.
void copy_to_huge_pages(const FixedSegment& segment) {
    constexpr std::uintptr_t huge = std::uintptr_t{2} << 20;
    const auto start = (segment.start + huge - 1) & ~(huge - 1);
    const auto end = segment.end & ~(huge - 1);
    if (start >= end) return;
    const auto length = end - start;
    void* reserved = ::mmap(nullptr, length + huge, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (reserved == MAP_FAILED) return;
    const auto base = reinterpret_cast<std::uintptr_t>(reserved);
    const auto copy = (base + huge - 1) & ~(huge - 1);
    if (copy > base) ::munmap(reserved, copy - base);
    if (base + huge > copy) ::munmap(reinterpret_cast<void*>(copy + length), base + huge - copy);
    auto* target = reinterpret_cast<void*>(copy);
    if (::madvise(target, length, MADV_HUGEPAGE) != 0) {
        ::munmap(target, length);
        return;
    }
    std::memcpy(target, reinterpret_cast<const void*>(start), length);
    if (::mprotect(target, length, segment.code ? PROT_READ | PROT_EXEC : PROT_READ) != 0 ||
        ::mremap(target, length, length, MREMAP_MAYMOVE | MREMAP_FIXED, reinterpret_cast<void*>(start)) == MAP_FAILED) {
        ::munmap(target, length);
        return;
    }
    // The copy has no file; name it for /proc/PID/maps and crash reports. A
    // kernel built without such names refuses, and leaves it unnamed.
#ifdef PR_SET_VMA
    ::prctl(PR_SET_VMA, PR_SET_VMA_ANON_NAME, start, length, segment.code ? "neura code" : "neura constants");
#endif
}

std::string first_line(const char* path) {
    std::ifstream file(path);
    std::string line;
    std::getline(file, line);
    return line;
}

} // namespace

bool huge_pages_offered(std::string_view modes, std::string_view size_modes) {
    const auto chosen = [](std::string_view all, std::string_view mode) { return all.find(mode) != std::string_view::npos; };
    if (!size_modes.empty() && !chosen(size_modes, "[inherit]")) return !chosen(size_modes, "[never]");
    return !modes.empty() && !chosen(modes, "[never]");
}

bool map_segments_in_huge_pages() {
    if (sanitized_build) return false;
    if (const char* keep = std::getenv("NEURA_ZYGOTE_FILE_CODE"); keep != nullptr && std::string_view(keep) == "1") return false;
    // Another thread could be running code while its pages move.
    if (!single_threaded()) return false;
    // Without huge pages, fork would copy an entry for each 4 KiB page.
    if (!huge_pages_offered(first_line("/sys/kernel/mm/transparent_hugepage/enabled"),
                            first_line("/sys/kernel/mm/transparent_hugepage/hugepages-2048kB/enabled"))) {
        return false;
    }
    // Read the whole list before changing a segment.
    std::vector<FixedSegment> segments;
    ::dl_iterate_phdr(add_fixed_segments, &segments);
    for (const auto& segment : segments) copy_to_huge_pages(segment);
    return true;
}

} // namespace neura::server
#endif
