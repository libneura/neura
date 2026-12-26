// The segments that a worker zygote moves into huge pages
// (src/server/huge_segments.hpp), on the runtime library itself:
// neura_huge_segments_tests <libneura-core> <1 when cmake/huge-segments.ld laid it out>
#include "server/huge_segments.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <fstream>
#include <iterator>
#include <link.h>
#include <sstream>
#include <string>
#include <vector>

namespace {

constexpr std::uintptr_t huge = std::uintptr_t{2} << 20;
int failures = 0;

void check(bool condition, const std::string& message) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", message.c_str());
        ++failures;
    }
}

struct Library {
    std::string path;
    std::uintptr_t base = 0;
    std::vector<ElfW(Phdr)> segments;
};

int find_library(dl_phdr_info* info, std::size_t, void* data) {
    auto& library = *static_cast<Library*>(data);
    if (info->dlpi_name == nullptr || library.path != info->dlpi_name) return 0;
    library.base = info->dlpi_addr;
    for (int i = 0; i < info->dlpi_phnum; ++i) {
        if (info->dlpi_phdr[i].p_type == PT_LOAD) library.segments.push_back(info->dlpi_phdr[i]);
    }
    return 1;
}

struct Mapping {
    std::uintptr_t start, end;
    std::string permissions;
    bool file;
};

std::vector<Mapping> mappings() {
    std::vector<Mapping> result;
    std::ifstream maps("/proc/self/maps");
    std::string line;
    while (std::getline(maps, line)) {
        std::istringstream fields(line);
        std::string span, permissions, offset, device, inode;
        fields >> span >> permissions >> offset >> device >> inode;
        const auto dash = span.find('-');
        result.push_back({std::stoull(span.substr(0, dash), nullptr, 16), std::stoull(span.substr(dash + 1), nullptr, 16),
                          permissions, inode != "0"});
    }
    return result;
}

void test_huge_pages_offered() {
    using neura::server::huge_pages_offered;
    const std::string always = "[always] madvise never", madvise = "always [madvise] never", never = "always madvise [never]";
    check(huge_pages_offered(always, "") && huge_pages_offered(madvise, ""), "without a switch for the size, the first one offers huge pages");
    check(!huge_pages_offered(never, "") && !huge_pages_offered("", ""), "without a switch for the size, the first one refuses huge pages");
    const std::string inherit = "always [inherit] madvise never";
    check(huge_pages_offered(madvise, inherit) && !huge_pages_offered(never, inherit), "a size that inherits follows the first switch");
    check(!huge_pages_offered(always, "always inherit madvise [never]"), "a size switched off is off");
    check(huge_pages_offered(never, "always inherit [madvise] never") && huge_pages_offered(never, "[always] inherit madvise never"),
          "a size switched on is on");
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    test_huge_pages_offered();
    Library library;
    library.path = argv[1];
    void* loaded = ::dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (loaded == nullptr) {
        std::fprintf(stderr, "%s\n", ::dlerror());
        return 1;
    }
    ::dl_iterate_phdr(find_library, &library);
    check(!library.segments.empty(), "the library's segments are found");

    if (std::strcmp(argv[2], "1") == 0) {
        for (const auto& segment : library.segments) {
            // More would cost the library's address its random bits.
            check(segment.p_align <= 4096, "a segment asks for no more than a page's alignment");
            if ((segment.p_flags & PF_W) != 0) continue;
            check(segment.p_vaddr % huge == 0, "code and constants start a huge page");
            // Else the kernel cannot map the file's own large pages.
            check(segment.p_offset % huge == 0, "code and constants start a large page of the file");
            if ((segment.p_flags & PF_X) != 0) check(segment.p_memsz % huge == 0, "the code ends a huge page");
        }
    }

    const bool moved = neura::server::map_segments_in_huge_pages();
    const auto after = mappings();
    check(std::ranges::none_of(after, [](const Mapping& m) { return m.permissions[1] == 'w' && m.permissions[2] == 'x'; }),
          "no mapping is writable and executable");
    if (!moved) {
        std::puts("skipped: a sanitizer build, or no transparent huge pages");
        return failures == 0 ? 77 : 1;
    }

    std::ifstream file(argv[1], std::ios::binary);
    const std::string content{std::istreambuf_iterator<char>(file), {}};
    int whole = 0;
    for (const auto& segment : library.segments) {
        const auto start = library.base + segment.p_vaddr, end = start + segment.p_memsz;
        const bool fixed = (segment.p_flags & PF_W) == 0;
        // The dynamic loader's tables, at the start of the file, stay there.
        const bool tables = fixed && segment.p_offset == 0 && (segment.p_flags & PF_X) == 0;
        const auto name = "the segment at " + std::to_string(segment.p_vaddr);
        const auto low = (start + huge - 1) & ~(huge - 1), high = tables ? low : end & ~(huge - 1);
        if (fixed && low < high) ++whole;
        for (const auto& mapping : after) {
            if (mapping.end <= start || mapping.start >= end) continue;
            const bool inside = low < high && mapping.start < high && mapping.end > low;
            if (fixed) {
                check(mapping.permissions == ((segment.p_flags & PF_X) != 0 ? "r-xp" : "r--p"), name + " keeps its protection");
                check(mapping.file == !inside, name + (inside ? " has left its file" : tables ? " keeps its file" : " keeps its file outside whole pages"));
            } else if (mapping.start < library.base + segment.p_vaddr + segment.p_filesz) {
                check(mapping.file, name + ", writable, keeps its file");
            }
        }
        if (fixed) {
            check(std::memcmp(reinterpret_cast<const void*>(start), content.data() + segment.p_offset, segment.p_filesz) == 0,
                  name + " holds what its file holds");
        }
    }
    // Some file systems let a library start between two huge pages. The
    // constants can then be too short to hold a whole one.
    check(whole == 2 || (whole == 1 && library.base % huge != 0), "code and constants have whole huge pages to move");
    if (failures == 0) std::puts("huge segments: ok");
    return failures == 0 ? 0 : 1;
}
