#pragma once

// An allocator for the life of a one-shot request worker (Linux with glibc).
// The worker runs one request and exits, so its memory need not go back: after
// activation an allocation takes a block of its size that the thread freed, or
// advances a pointer in a private region, and glibc's locks, bins and the
// copies of the zygote's written heap pages they cause are not paid for.
//
// The program that links worker_arena.cpp has its own malloc family, which
// the shared libraries use too. Until activate_worker_arena it only forwards
// to glibc. Sanitizer builds leave it out.
//
// After activation:
//  - an allocation below worker_arena_large bytes comes from the region, at
//    most worker_arena_bytes in all, and freeing it keeps it for the thread's
//    next allocation of its size class; past the region, and for large ones,
//    glibc serves, and freeing those works as before;
//  - freeing a block allocated before activation does nothing: the worker
//    has no use for the memory, and writing it would copy the zygote's page.

#include <cstddef>

namespace neura::server {

inline constexpr std::size_t worker_arena_bytes = std::size_t{4} << 20;
inline constexpr std::size_t worker_arena_large = std::size_t{128} << 10;

// Starts serving from a region of `capacity` bytes. Only for a process that
// ends after one request. False where there is no arena or no memory for it;
// allocation then stays with glibc.
bool activate_worker_arena(std::size_t capacity = worker_arena_bytes);

// The bytes handed out of the region, headers included.
std::size_t worker_arena_used();

// Whether `memory` lies in the region.
bool in_worker_arena(const void* memory);

} // namespace neura::server
