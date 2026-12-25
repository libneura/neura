#pragma once

#include <string_view>

namespace neura::server {

#ifdef __linux__
// Whether the kernel gives 2 MiB transparent huge pages to memory that asks
// for them. `modes` is the line in transparent_hugepage/enabled, with the
// chosen mode in brackets; `size_modes` the one in hugepages-2048kB/enabled,
// which decides unless it says inherit, and is empty on a kernel without it.
bool huge_pages_offered(std::string_view modes, std::string_view size_modes);

// A forked process shares its parent's anonymous memory through the page
// tables that fork copies, but maps a file's pages anew, with a page fault
// near each place it first reads. A worker runs code from about sixty
// places in the runtime library alone, at about 2 us a fault, a tenth of
// the cost of an isolated request. Fork copies a huge page of anonymous
// memory with one entry, where 4 KiB pages would cost it more than the
// faults they save. So copy the whole 2 MiB pages within the zygote's code
// and constants into anonymous huge pages, which every worker then starts
// with mapped. They stay shared, as nothing writes them. The parts outside
// such pages, and the libraries too small to hold one, stay mapped from
// their files, and so does a segment with only the tables that the dynamic
// loader reads. cmake/huge-segments.ld places the runtime library's code and
// constants at the start of such pages, and ends its code at the end of one.
//
// Profilers and sanitizers name a function by the file mapped at its
// address, which the copy does not have. A sanitizer build keeps the files,
// and so does a zygote started with NEURA_ZYGOTE_FILE_CODE=1, for a profile.
//
// Only in a process with one thread. False when it left every segment as it
// was: also for a sanitizer build, or without transparent huge pages.
bool map_segments_in_huge_pages();
#endif

} // namespace neura::server
