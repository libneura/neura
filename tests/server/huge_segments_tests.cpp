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

// This program or a library that it has loaded.
struct Object {
    std::string path;
    std::uintptr_t base = 0;
    std::vector<ElfW(Phdr)> segments;
};

int add_object(dl_phdr_info* info, std::size_t, void* data) {
    Object object;
    object.path = info->dlpi_name == nullptr || *info->dlpi_name == '\0' ? "/proc/self/exe" : info->dlpi_name;
    if (object.path.find('/') == std::string::npos) return 0; // the kernel's vdso, which has no file
    object.base = info->dlpi_addr;
    for (int i = 0; i < info->dlpi_phnum; ++i) {
        if (info->dlpi_phdr[i].p_type == PT_LOAD) object.segments.push_back(info->dlpi_phdr[i]);
    }
    static_cast<std::vector<Object>*>(data)->push_back(object);
    return 0;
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

// What the fixed segments of an object, code or constants, came to.
struct Moves {
    int code = 0;          // segments of code
    int moved_code = 0;    // of these, segments that hold a whole huge page
    int constants = 0;     // segments of constants
    int moved = 0;         // fixed segments that hold a whole huge page
    int kept = 0;          // fixed segments that hold none
};

// A fixed segment has left its file exactly where a whole huge page lies in
// it, as its address and size say; everything else of the object is where the
// loader mapped it, with the protection and the contents it had.
Moves check_moves(const Object& object, const std::vector<Mapping>& after) {
    Moves moves;
    std::ifstream file(object.path, std::ios::binary);
    const std::string content{std::istreambuf_iterator<char>(file), {}};
    for (const auto& segment : object.segments) {
        const auto start = object.base + segment.p_vaddr, end = start + segment.p_memsz;
        const bool fixed = (segment.p_flags & PF_W) == 0, code = (segment.p_flags & PF_X) != 0;
        // The dynamic loader's tables, at the start of the file, stay there.
        const bool tables = fixed && segment.p_offset == 0 && !code;
        const auto name = object.path + ": the segment at " + std::to_string(segment.p_vaddr);
        const auto low = (start + huge - 1) & ~(huge - 1), high = end & ~(huge - 1);
        const bool whole = fixed && !tables && low < high;
        if (fixed && !tables) {
            ++(code ? moves.code : moves.constants);
            ++(whole ? moves.moved : moves.kept);
            if (code && whole) ++moves.moved_code;
        }
        std::uintptr_t outside = 0; // bytes of the segment that have left the file
        for (const auto& mapping : after) {
            if (mapping.end <= start || mapping.start >= end) continue;
            if (fixed) {
                check(mapping.permissions == (code ? "r-xp" : "r--p"), name + " keeps its protection");
                if (mapping.file) continue;
                check(whole && mapping.start >= low && mapping.end <= high, name + " keeps its file outside whole pages");
                outside += mapping.end - mapping.start;
            } else if (mapping.start < start + segment.p_filesz) {
                check(mapping.file, name + ", writable, keeps its file");
            }
        }
        check(outside == (whole ? high - low : 0), name + (whole ? " has left its file in every whole page" : " stays in its file"));
        if (fixed) {
            check(content.size() >= segment.p_offset + segment.p_filesz &&
                      std::memcmp(reinterpret_cast<const void*>(start), content.data() + segment.p_offset, segment.p_filesz) == 0,
                  name + " holds what its file holds");
        }
    }
    return moves;
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    test_huge_pages_offered();
    void* loaded = ::dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (loaded == nullptr) {
        std::fprintf(stderr, "%s\n", ::dlerror());
        return 1;
    }
    std::vector<Object> objects;
    ::dl_iterate_phdr(add_object, &objects);
    const auto library = std::ranges::find(objects, argv[1], &Object::path);
    if (library == objects.end() || library->segments.empty()) {
        std::fputs("FAIL: the library's segments are found\n", stderr);
        return 1;
    }
    const bool laid_out = std::strcmp(argv[2], "1") == 0;

    if (laid_out) {
        for (const auto& segment : library->segments) {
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

    int kept = 0;
    for (const auto& object : objects) {
        const auto moves = check_moves(object, after);
        kept += moves.kept;
        if (&object != &*library) continue;
        // Its code is many huge pages long. Whether its constants hold one
        // depends on what is built in, on the linker and on the address.
        check(moves.code == 1 && moves.moved_code == 1, "the library's code has whole huge pages to move");
        if (laid_out) check(moves.constants == 1, "the library's constants are a segment of their own");
        std::printf("the library: %d fixed segment(s) moved, %d without a whole huge page\n", moves.moved, moves.kept);
    }
    check(kept > 0, "a segment without a whole huge page is among those loaded");
    if (failures == 0) std::puts("huge segments: ok");
    return failures == 0 ? 0 : 1;
}
