#pragma once

#include "addressable.hpp"
#include "nvr/image.hpp"
#include "sweep_reclaimer.hpp"
#include "util/huge_pages.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

// Whether this translation unit is built with AddressSanitizer. The heap then
// takes every block from malloc and returns it to free, so
// that the sanitizer sees each entry's bounds and lifetime, unless
// NEURA_HEAP_POOL_UNDER_SANITIZERS is defined (the CMake option of that
// name): then the size-class pool is used and poisons the blocks it holds.
#if defined(__SANITIZE_ADDRESS__)
#define NEURA_HEAP_ADDRESS_SANITIZER 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define NEURA_HEAP_ADDRESS_SANITIZER 1
#endif
#endif
#if defined(NEURA_HEAP_ADDRESS_SANITIZER)
#include <sanitizer/asan_interface.h>
#endif
#if defined(__linux__) && !defined(NEURA_WASM_RUNTIME) && !defined(NEURA_HEAP_ADDRESS_SANITIZER)
#define NEURA_HEAP_FLAT_TABLE 1
#include <mutex>
#include <sys/mman.h>
#include <unistd.h>
#endif

// NEURA_HEAP_ANNOTATE_LISTS (the CMake option of that name, ASan builds only):
// tell AddressSanitizer which part of a list's buffer holds elements, with
// __sanitizer_annotate_contiguous_container, so that an access in the spare
// capacity [count, capacity) is reported as a container overflow. Only the
// heap annotates, so only the heap may write a list's count. Machine code that
// appends inline would leave the annotation behind the count, but it does so
// only where native_allocation() holds, which is false in every ASan build.
// The Tier 3 interpreter returns to this heap's append under the option.
#if defined(NEURA_HEAP_ANNOTATE_LISTS) && !defined(NEURA_HEAP_ADDRESS_SANITIZER)
#undef NEURA_HEAP_ANNOTATE_LISTS
#endif

// The element accessors are inlined into the executor's state operations;
// widening and list growth, which are rare, are kept out of them.
#if defined(__GNUC__) || defined(__clang__)
#define NEURA_HEAP_INLINE [[gnu::always_inline]] inline
#define NEURA_HEAP_OUT_OF_LINE [[gnu::noinline]]
#else
#define NEURA_HEAP_INLINE inline
#define NEURA_HEAP_OUT_OF_LINE
#endif

namespace neura::nvm {

// The heap of one execution (docs/runtime/NVM.md, "Heap and objects" and
// "Garbage collection"): every object, array, list, text, and bytes entry,
// named by handles that count up from one and are never reused.
//
// Callers name an entry by a Heap::Ref obtained from find(), read and write
// it through the operations below, and build new entries through create_*()
// or a Builder. How an entry is stored is published for native code only
// ("Published layout" below); C++ callers use the operations. The heap
// applies no language rule: the executor checks types, indices,
// initialization, limits, and the collection schedule before it calls an
// operation, and every operation here assumes those checks passed.
//
// Values are slot bits: a reference is its handle, a scalar its bits as a
// frame slot holds them. An element or field reads back exactly the bits
// that were stored.

enum class EntryKind : std::uint8_t { Object, Array, List, Text, Bytes };

// Bytes per element of an array or list as the heap may store it, and the
// unit of the bulk copies. Text and bytes entries hold one byte per element.
enum class ElementWidth : std::uint8_t { W1 = 1, W2 = 2, W4 = 4, W8 = 8 };

// The width an element of type `element` needs: its bit width for a scalar,
// one byte for a Boolean, eight bytes for a reference.
inline ElementWidth element_width(const nvr::Type& element) {
    switch (element.kind) {
    case nvr::TypeKind::Bool: return ElementWidth::W1;
    case nvr::TypeKind::Unsigned:
    case nvr::TypeKind::Signed:
    case nvr::TypeKind::Float:
    case nvr::TypeKind::BFloat:
        return element.width <= 8 ? ElementWidth::W1
             : element.width <= 16 ? ElementWidth::W2
             : element.width <= 32 ? ElementWidth::W4 : ElementWidth::W8;
    default: return ElementWidth::W8;
    }
}

class WorkerArrayArena;

namespace detail {
// This thread's `Cache`, or null once the thread has destroyed it. An object
// of the thread that is older than the cache, such as a thread_local owner of
// a heap, is destroyed after it and must free what it would have cached.
//
// Looked up at each call: a request of the server host may wait in a host
// call and go on on another thread, and a function that this is inlined into
// could keep the first thread's address.
template<typename Cache>
NEURA_HEAP_OUT_OF_LINE Cache* thread_cache() noexcept {
    static thread_local bool ended = false; // Has no destructor: readable until the thread is gone.
    struct Owner : Cache {
        ~Owner() { ended = true; }
    };
    if (ended) [[unlikely]] return nullptr;
    static thread_local Owner owner;
    return &owner;
}
} // namespace detail

class Heap {
    struct Entry;
    struct Page;

public:
    // A live entry. Null means "not live": nil, a handle never assigned, or
    // one that was freed or collected. A Ref stays valid while its entry is
    // live, across allocations, list growth, widening, and collections that
    // keep the entry (the heap never moves an entry's header); it is invalid
    // once free() or a sweep removes the entry. It is a name only: it exposes
    // no storage.
    class Ref {
    public:
        Ref() = default;
        explicit operator bool() const { return entry_ != nullptr; }
        bool operator==(const Ref&) const = default;

    private:
        friend class Heap;
        explicit Ref(Entry* entry) : entry_(entry) {}
        Entry* entry_ = nullptr;
    };

    // The elements of an array or list, or the bytes of a text or bytes
    // entry, in place: `length` elements of `width` bytes each, in host
    // byte order. Read-only. Valid until the next call of a non-const
    // operation of this heap (any that can allocate, write, grow or shrink a
    // list, collect, or free); a Builder does not invalidate it. `width` is
    // the storage width. An entry's storage width may be wider than its
    // declared width (declared_width()): a store of a value with a bit above
    // the storage width moves the elements to eight-byte storage first. A
    // reader decides how to read the view by `width` only.
    struct ElementView {
        const void* data = nullptr;
        std::size_t length = 0;
        ElementWidth width = ElementWidth::W8;
    };

    // A bounded, initialized W8 payload owned outside the heap until
    // authority publishes it. No managed Ref, page, or handle leaves Heap.
    // Callers must establish the element type is a scalar integer. This
    // deliberately does not support packed or potentially widening storage.
    class FinalizedWideArray {
    public:
        static constexpr std::size_t max_cells = 16;
        FinalizedWideArray(const FinalizedWideArray&) = delete;
        FinalizedWideArray& operator=(const FinalizedWideArray&) = delete;
        FinalizedWideArray(FinalizedWideArray&&) noexcept = default;
        FinalizedWideArray& operator=(FinalizedWideArray&&) noexcept = default;

        static std::optional<FinalizedWideArray> build(std::uint32_t type, std::span<const std::uint64_t> words) {
            if (words.empty() || words.size() > max_cells) return std::nullopt;
            auto bytes = std::make_unique_for_overwrite<std::uint64_t[]>(words.size());
            std::ranges::copy(words, bytes.get());
            return FinalizedWideArray(type, words.size(), std::move(bytes));
        }

        std::uint32_t type() const { return type_; }
        std::span<const std::uint64_t> words() const {
            if (!data_) return {};
            return {data_.get(), count_};
        }

    private:
        friend class Heap;
        friend class WorkerArrayArena;
        FinalizedWideArray(std::uint32_t type, std::size_t count, std::unique_ptr<std::uint64_t[]> data)
            : type_(type), count_(count), data_(std::move(data)) {}
        std::uint32_t type_;
        std::size_t count_;
        std::unique_ptr<std::uint64_t[]> data_;
    };

    class Builder;

    Heap() = default;
    Heap(const Heap&) = delete;
    Heap& operator=(const Heap&) = delete;
    ~Heap() {
#ifndef NEURA_WASM_RUNTIME
        sweep_reclaimer_.reset();
#endif
        release_all();
#if !defined(NEURA_HEAP_ADDRESS_SANITIZER) && !defined(NEURA_WASM_RUNTIME)
        auto* tls = detail::thread_cache<TlsPageCache>();
        for (auto* page : free_pages_) {
            if (!tls || !tls->put(page)) delete page;
        }
#else
        for (auto* page : free_pages_) delete page;
#endif
#ifdef NEURA_HEAP_FLAT_TABLE
        if (flat_) release_flat_table(flat_, flat_capacity_, blocks_.native.last < flat_high_ ? blocks_.native.last + 1 : flat_high_);
#endif
    }

    // --- Lookup ---------------------------------------------------------

    // The entry a reference word names, or a null Ref. The only way to turn
    // a handle into an entry; the executor's checked lookups (`entry`,
    // `typed_entry`) wrap it with their traps.
    NEURA_HEAP_INLINE Ref find(std::uint64_t handle) const {
#ifdef NEURA_HEAP_FLAT_TABLE
        if (handle < handle_table_.flat_limit) [[likely]] return Ref{handle_table_.flat[handle]};
#endif
        const auto page = handle >> page_bits;
        if (page >= pages_.size() || !pages_[page]) return Ref{};
        return Ref{pages_[page]->entries[handle & page_mask]};
    }

    // The highest handle ever assigned; zero before the first allocation.
    // The executor's handle limit counts it.
    std::uint64_t last_handle() const { return blocks_.native.last; }

    // Owner-only invalidation of copied edge rows. A newly published entry
    // starts dirty. Clear only after copying its current row. Retired entries
    // are detected by missing handles (handles are never reused). A physical
    // bit cannot distinguish aliases, so skip shared rows at capture and
    // reject a changed storage revision, even if the alias was already freed.
    static constexpr std::uint8_t gc_dirty_flag_mask() { return gc_dirty_flag; }
    static constexpr std::uint8_t old_gen_flag_mask() { return old_gen_flag; }
    // What the heap and native code record about writes that may put a
    // reference into an old entry (one that carries old_gen_flag). Native
    // code reaches it through old_gen_dirty_ptr(), by these offsets.
    //   - `log`: written old objects and sequences, once each. A logged
    //     entry loses its flag until the collector restores it.
    //   - `elements`: a raw reference store without a known owner. Only
    //     this fallback needs a scan of all old reference sequences.
    //   - `dirty`: anything else: a full log, a freed or published old entry.
    struct OldWrites {
        std::uint8_t dirty = 0;
        std::uint8_t elements = 0;
        Entry** next = nullptr;
        Entry** end = nullptr;
    };
    static constexpr std::int32_t old_elements_offset() { return offsetof(OldWrites, elements); }
    static constexpr std::int32_t old_log_next_offset() { return offsetof(OldWrites, next); }
    static constexpr std::int32_t old_log_end_offset() { return offsetof(OldWrites, end); }
    static constexpr std::size_t old_log_capacity = 1024;
    std::uint8_t* old_gen_dirty_ptr() noexcept { return &old_writes_.dirty; }
    // Any of the three: all the minor collections that keep an exact old
    // generation need to know.
    bool old_gen_dirty() const noexcept {
        return old_writes_.dirty != 0 || old_writes_.elements != 0 || old_writes_.next != old_log_.get();
    }
    bool old_writes_dirty() const noexcept { return old_writes_.dirty != 0; }
    bool old_elements_written() const noexcept { return old_writes_.elements != 0; }
    // Forgets what was recorded. The entries of the log keep the flag they
    // have: the caller has given it back, or is about to sweep them.
    void clear_old_gen_dirty() noexcept {
        old_writes_.dirty = 0;
        old_writes_.elements = 0;
        old_writes_.next = old_log_.get();
    }
    void mark_old_gen_dirty() noexcept { old_writes_.dirty = 1; }
    // What the record says beyond the log, which it then no longer says.
    bool take_old_dirty() noexcept { return std::exchange(old_writes_.dirty, std::uint8_t{0}) != 0; }
    bool take_old_elements() noexcept { return std::exchange(old_writes_.elements, std::uint8_t{0}) != 0; }
    // Empties the log without looking at its entries, which a whole sweep
    // may have freed; the record still says that something was written.
    void drop_old_log() noexcept {
        if (old_writes_.next == old_log_.get()) return;
        old_writes_.dirty = 1;
        old_writes_.next = old_log_.get();
    }
    // Whether freeing an old entry counts as a write (it does for the minor
    // collections that keep an exact old generation).
    void old_free_is_write(bool on) noexcept { old_free_is_write_ = on; }
    // Whether old entries carry their marks from one collection to the next
    // (an incremental major mark); check() allows marks only then.
    void keeps_marks(bool on) noexcept { keeps_marks_ = on; }
    // Each logged object, in the order they were written, with its flag back.
    template <typename Visit>
    void take_old_log(Visit&& visit) {
        for (auto** at = old_log_.get(); at != old_writes_.next; ++at) {
            (*at)->flags |= old_gen_flag;
            visit(Ref{*at});
        }
        old_writes_.next = old_log_.get();
    }
    // Each logged object, which stays in the log without its flag.
    template <typename Visit>
    void visit_old_log(Visit&& visit) const {
        for (auto** at = old_log_.get(); at != old_writes_.next; ++at) visit(Ref{*at});
    }
    // A write to the old object at `entry` from code that holds only the
    // record's address and the entry's (tier 3's interpreter).
    static void log_old_write(std::uint8_t* record, std::uint64_t entry) noexcept {
        auto* writes = reinterpret_cast<OldWrites*>(record);
        auto* item = reinterpret_cast<Entry*>(static_cast<std::uintptr_t>(entry));
        if (writes->next == writes->end) {
            writes->dirty = 1;
            return;
        }
        *writes->next++ = item;
        item->flags &= static_cast<std::uint8_t>(~old_gen_flag);
    }
    static void note_old_elements(std::uint8_t* record) noexcept { reinterpret_cast<OldWrites*>(record)->elements = 1; }
    void clear_mark_only(Ref ref) noexcept { ref.entry_->flags &= static_cast<std::uint8_t>(~marked_flag); }
    void track_gc_writes() noexcept {
        if (std::exchange(track_gc_writes_, true)) return;
#ifndef NEURA_WASM_RUNTIME
        // Usually enabled on an empty heap. Include pre-existing handles
        // when a caller enables tracking after initialization.
        for (auto index : live_pages_) {
            if (auto* page = pages_[index])
                for (auto* item : page->slots())
                    if (item) page->charge += Page::contribution(item);
        }
#endif
    }
    bool gc_dirty(Ref ref) const noexcept { return (ref.entry_->flags & gc_dirty_flag) != 0; }
    void clear_gc_dirty(Ref ref) noexcept { ref.entry_->flags &= static_cast<std::uint8_t>(~gc_dirty_flag); }
    std::uint64_t storage_revision() const noexcept { return storage_revision_; }

    // Opt in for the allocator experiment. The limit is checked by the VM
    // before assigning a handle; a reserved slot conveys no reference.
    void prefetch_handle_pages(std::uint64_t limit, std::size_t ahead = 3) {
        prefetch_handle_limit_ = limit;
        prefetch_ahead_ = ahead;
    }

#ifdef NEURA_WASM_RUNTIME
    // Inspection between steps. Clear the collector's marks without a
    // sweep, visiting each reachable handle but counting aliased storage
    // just once. No change to collection thresholds or handle lifetimes.
    template<typename Visit>
    void inspect_marks(Visit&& visit) {
        for_each([&](std::uint64_t h, Ref ref) {
            if (clear_mark(h, ref.entry_)) visit(ref, !shared_handle(h) || mark(ref));
        });
        for (const auto& [h, alias] : storage_aliases_) {
            if (shared_handle(h)) find(h).entry_->flags &= static_cast<std::uint8_t>(~marked_flag);
        }
    }

    // Recreate gaps left by collection without allocating dummy entries.
    void restore_watermark(std::uint64_t last) {
        if (last < last_handle()) throw std::invalid_argument("non-monotonic heap checkpoint");
        blocks_.native.last = last;
    }
    void restore_version(Ref ref, std::uint64_t value) { note_gc_write(ref); list(ref).version = value; }
    void restore_identity(Ref ref, std::uint64_t value) {
        note_gc_write(ref);
        object(ref).identity = value;
        last_identity_ = std::max(last_identity_, value);
    }
    void restore_identity_counter(std::uint64_t last) {
        if (last < last_identity_) throw std::invalid_argument("non-monotonic identity checkpoint");
        last_identity_ = last;
    }
#endif

    // The lowest live handle above `handle`, or zero when there is none:
    // the live entries in handle order, for comparing two heaps entry by
    // entry.
    std::uint64_t next_live(std::uint64_t handle) const {
        const auto from = handle + 1;
        if (from == 0 || from > blocks_.native.last) return 0;
        const auto first = from >> page_bits;
        // A trace usually resumes inside a dense page. Scan its remaining
        // slots directly and search the sparse index only on a page miss.
        // Restored watermarks can extend beyond the allocated page table.
        if (first >= pages_.size()) return 0;
        if (const auto* stored = pages_[first]) {
            for (auto index = static_cast<std::size_t>(from & page_mask); index < page_size; ++index) {
                if (stored->entries[index]) return (first << page_bits) | index;
            }
        }
        for (auto at = std::upper_bound(live_pages_.begin(), live_pages_.end(), first); at != live_pages_.end(); ++at) {
            const auto page = *at;
            if (page > (blocks_.native.last >> page_bits)) break;
            const auto& stored = pages_[page];
            if (!stored) continue;
            for (std::size_t index = 0; index < page_size; ++index) {
                if (stored->entries[index]) return (static_cast<std::uint64_t>(page) << page_bits) | index;
            }
        }
        return 0;
    }

    // Calls `visit(handle, ref)` for every live entry in handle order. The
    // visitor must not change the heap.
    template <typename Visit>
    void for_each(Visit&& visit) const {
        for (const auto page : live_pages_) {
            if (page > (blocks_.native.last >> page_bits)) break;
            if (!pages_[page]) continue;
            for (std::size_t index = 0; index < page_size; ++index) {
                if (auto* item = pages_[page]->entries[index]) {
                    visit((static_cast<std::uint64_t>(page) << page_bits) | index, Ref{item});
                }
            }
        }
    }

    // --- Every entry ----------------------------------------------------

    EntryKind kind(Ref ref) const { return ref.entry_->kind; }

    // The layout of an object; the type index of an array, list, text, or
    // bytes entry.
    std::uint32_t type(Ref ref) const { return ref.entry_->type; }

    // The heap cells the entry counts for in the executor's accounting
    // (`peak_heap_cells`): one for the entry, plus one per object field,
    // collection element, or text or bytes byte, whatever the storage.
    std::uint64_t cells(Ref ref) const { return 1 + ref.entry_->count; }
    static std::uint64_t object_cells(std::size_t fields) { return 1 + std::uint64_t{fields}; }
    static std::uint64_t collection_cells(std::uint64_t length) { return 1 + length; }
    static std::uint64_t text_cells(std::size_t bytes) { return 1 + std::uint64_t{bytes}; }

    // The longest array or list the heap can represent:
    // std::vector<std::uint64_t>().max_size(), whatever the storage. It
    // depends on the standard library, and a RepeatCollection longer than it
    // traps with its own detail text, so the value is kept as it is.
    static std::size_t max_elements() {
#ifdef NEURA_WASM_RUNTIME
        return (detail::addressable_bytes - sizeof(ArrayEntry)) / sizeof(std::uint64_t);
#else
        return std::vector<std::uint64_t>().max_size();
#endif
    }

    // True when the entry has no field and no element: nothing to trace.
    bool leaf(Ref ref) const { return text_like(ref.entry_->kind) || ref.entry_->count == 0; }

    // --- Objects --------------------------------------------------------

    std::size_t field_count(Ref ref) const { return static_cast<std::size_t>(ref.entry_->count); }

    bool initialized(Ref ref, std::uint32_t field) const {
        return field_initialized(object(ref), field);
    }

    // The field's bits; zero, and meaningless, while it is not initialized.
    std::uint64_t field(Ref ref, std::uint32_t field) const { return field_words(object(ref))[field]; }

    // Stores a field and marks it initialized.
    void set_field(Ref ref, std::uint32_t field, std::uint64_t bits) {
        note_gc_write(ref);
        auto& item = object(ref);
        field_words(item)[field] = bits;
        set_field_flag(item, field);
    }

    // Puts back a field and its initialized flag as an undo log recorded
    // them.
    void restore_field(Ref ref, std::uint32_t field, std::uint64_t bits, bool initialized) {
        note_gc_write(ref);
        auto& item = object(ref);
        field_words(item)[field] = bits;
        set_field_flag(item, field, initialized);
    }

    // --- Arrays, lists, text, and bytes ---------------------------------

    // Elements of an array or list; bytes of a text or bytes entry.
    std::size_t length(Ref ref) const { return static_cast<std::size_t>(ref.entry_->count); }
#ifdef NEURA_WASM_RUNTIME
    // Bulk appends in a cooperative slice must leave a potentially
    // failing allocation to the individual append which requested it.
    std::size_t spare_list_words(Ref ref) const { return list(ref).capacity - length(ref); }
#endif

    // Element `index` (below length()): an array or list element's bits, or
    // a text or bytes entry's byte zero-extended.
    NEURA_HEAP_INLINE std::uint64_t element(Ref ref, std::size_t index) const {
        const auto& item = sequence(ref);
        const auto width = item.head.widths.storage;
        return load(item.data + index * static_cast<std::size_t>(width), width);
    }

    // Stores element `index` (below length()) of an array or list.
    NEURA_HEAP_INLINE void set_element(Ref ref, std::size_t index, std::uint64_t bits) {
        note_gc_write(ref);
        auto& item = sequence(ref);
        auto width = item.head.widths.storage;
        if (!fits(bits, width)) [[unlikely]] {
            widen(ref);
            width = ElementWidth::W8;
        }
        store(bits, item.data + index * static_cast<std::size_t>(width), width);
    }

    // A byte-only store into an existing region array. A caller must have
    // proved exclusive ownership of this physical buffer and externally
    // excluded allocator/shape/handle-table mutation and collection. Unlike
    // set_element(), this never widens, reallocates, marks, changes metadata,
    // journals, or consults allocator state. The decoded type still has to
    // prove a scalar (non-reference) element at the VM boundary.
    bool store_existing_wide_region_word(Ref ref, std::uint64_t index, std::uint64_t bits) noexcept {
        if (!ref || ref.entry_->kind != EntryKind::Array || !in_region(ref)) return false;
        const auto& item = sequence(ref);
        if (item.head.widths.declared != ElementWidth::W8 || item.head.widths.storage != ElementWidth::W8 ||
            index >= item.head.count) return false;
        store(bits, item.data + static_cast<std::size_t>(index) * 8, ElementWidth::W8);
        return true;
    }

    // The element width the entry was created with: the width its creator
    // passed for an array or list, W1 for text and bytes, W8 for an object.
    // Storage may be wider (ElementView).
    ElementWidth declared_width(Ref ref) const {
        return ref.entry_->kind == EntryKind::Object ? ElementWidth::W8 : ref.entry_->widths.declared;
    }

    // The elements in place (ElementView states how long that holds).
    ElementView elements(Ref ref) const {
        const auto& item = sequence(ref);
        return {item.data, static_cast<std::size_t>(item.head.count), item.head.widths.storage};
    }

    // Before a kernel writes elements() in place, at the width they have.
    void note_elements_written(Ref ref) noexcept {
        if (ref.entry_->count != 0) note_gc_write(ref);
    }

    // The bytes of a text or bytes entry, under the same validity rule as
    // ElementView.
    std::string_view text(Ref ref) const {
        const auto& item = sequence(ref);
        return {reinterpret_cast<const char*>(item.data), static_cast<std::size_t>(item.head.count)};
    }

    // Writes every element to `out`, `width` bytes each in host byte order,
    // keeping each element's low `width` bytes: length() * width bytes. A
    // text or bytes entry is copied as its bytes and requires W1.
    void copy_out(Ref ref, void* out, ElementWidth width) const {
        const auto& item = sequence(ref);
        auto* bytes = static_cast<unsigned char*>(out);
        const auto count = static_cast<std::size_t>(item.head.count);
        const auto storage = item.head.widths.storage;
        if (text_like(item.head.kind) || storage == width) {
            if (count != 0) std::memcpy(bytes, item.data, count * static_cast<std::size_t>(storage));
            return;
        }
        const auto w = static_cast<std::size_t>(width);
        const auto s = static_cast<std::size_t>(storage);
        for (std::size_t i = 0; i < count; ++i) store(load(item.data + i * s, storage), bytes + i * w, width);
    }

    // Stores elements 0 .. min(length(), count) - 1 of an array or list from
    // `in`, `width` bytes each in host byte order, zero-extended. Returns how
    // many it stored. A text or bytes entry is left unchanged and 0 returned.
    std::size_t copy_in(Ref ref, const void* in, std::size_t count, ElementWidth width) {
        auto& item = sequence(ref);
        if (text_like(item.head.kind)) return 0;
        const auto* bytes = static_cast<const unsigned char*>(in);
        const auto w = static_cast<std::size_t>(width);
        const auto stored = std::min(static_cast<std::size_t>(item.head.count), count);
        if (stored != 0) note_gc_write(ref);
        if (width > item.head.widths.storage) {
            std::uint64_t any = 0;
            for (std::size_t i = 0; i < stored; ++i) any |= load(bytes + i * w, width);
            if (!fits(any, item.head.widths.storage)) widen(ref);
        }
        const auto storage = item.head.widths.storage;
        if (storage == width) {
            if (stored != 0) std::memcpy(item.data, bytes, stored * w);
            return stored;
        }
        const auto s = static_cast<std::size_t>(storage);
        for (std::size_t i = 0; i < stored; ++i) store(load(bytes + i * w, width), item.data + i * s, storage);
        return stored;
    }

    // --- Lists ----------------------------------------------------------

    // Minimum elements on the first growth, before rounding to a block.
    // Builders and lists of words often grow past four at once. Native
    // append uses the same sizes when it can take a block directly.
    static constexpr std::size_t initial_list_capacity(std::size_t width) {
        return width == 1 ? 64 : (width == 8 ? 8 : 4);
    }

    // The structural version: incremented by one, modulo 2^64, by every
    // append() and remove() of the list. Zero for any other entry.
    std::uint64_t version(Ref ref) const {
        return ref.entry_->kind == EntryKind::List ? list(ref).version : 0;
    }

    // Adds an element at the end. The executor has already made room for
    // the cell (a safepoint) and counts it.
    void append(Ref ref, std::uint64_t bits) {
        note_gc_write(ref);
        auto& item = list(ref);
        if (!fits(bits, item.array.head.widths.storage)) widen(ref);
        if (item.array.head.count == item.capacity) grow(item);
        const auto width = item.array.head.widths.storage;
        annotate_list(item, item.array.head.count, item.array.head.count + 1);
        store(bits, item.array.data + item.array.head.count * static_cast<std::size_t>(width), width);
        ++item.array.head.count;
        ++item.version;
    }

    // Adds one aggregate element (NVR 1.7): its words, in order, as one
    // structural change, so the version rises by one. The list holds eight-byte
    // words (an aggregate collection is never narrowed), so no word widens it.
    void append_words(Ref ref, std::span<const std::uint64_t> words) {
        note_gc_write(ref);
        auto& item = list(ref);
#ifdef NEURA_WASM_RUNTIME
        // An unaddressable aggregate must fail before appending any words.
        const auto requested = detail::add_elements(static_cast<std::size_t>(item.array.head.count), words.size(),
                                                    detail::addressable_bytes / 8);
        if (requested > item.capacity) grow(item, requested);
#endif
        for (const auto bits : words) {
#ifndef NEURA_WASM_RUNTIME
            if (item.array.head.count == item.capacity) grow(item);
#endif
            annotate_list(item, item.array.head.count, item.array.head.count + 1);
            store(bits, item.array.data + item.array.head.count * 8, ElementWidth::W8);
            ++item.array.head.count;
        }
        ++item.version;
    }

    // The executor has reserved `count * words.size()` cells without
    // crossing a collection threshold. The caller checks addressability.
    void append_repeated(Ref ref, std::span<const std::uint64_t> words, std::size_t count) {
        note_gc_write(ref);
        auto& item = list(ref);
        if (words.size() == 1 && !fits(words.front(), item.array.head.widths.storage)) widen(ref);
        const auto length = static_cast<std::size_t>(item.array.head.count);
        const auto end = length + count * words.size();
        if (end > item.capacity) grow(item, end);
        const auto width = item.array.head.widths.storage;
        annotate_list(item, length, end);
        auto* dest = item.array.data + length * static_cast<std::size_t>(width);
        if (width == ElementWidth::W1) {
            std::memset(dest, static_cast<int>(words.front() & 0xffU), count);
        } else {
            for (std::size_t i = 0; i < count; ++i) {
                for (const auto word : words) {
                    store(word, dest, width);
                    dest += static_cast<std::size_t>(width);
                }
            }
        }
        item.array.head.count = end;
        item.version += count;
    }

    bool bytes_are_packed(Ref ref) const {
        return list(ref).array.head.widths.storage == ElementWidth::W1;
    }

    // A byte of a text or of a list whose bytes are packed. The caller checks
    // the bounds.
    std::uint8_t byte_at(Ref source, std::size_t index) const {
        return kind(source) == EntryKind::List ? list(source).array.data[index]
                                               : static_cast<std::uint8_t>(text(source)[index]);
    }

    // Makes the room that append_repeated(ref, words, count) makes.
    void reserve_run(Ref ref, std::span<const std::uint64_t> words, std::size_t count) {
        auto& item = list(ref);
        if (words.size() == 1 && !fits(words.front(), item.array.head.widths.storage)) widen(ref);
        const auto end = static_cast<std::size_t>(item.array.head.count) + count * words.size();
        if (end > item.capacity) grow(item, end);
    }

    // The caller checks list storage widths and bounds in the source list
    // or text.
    // The first byte was read by the circuit; the remaining bytes are read
    // here. Resolve the source buffer after growing in case it is this list.
    void append_byte_run(Ref ref, Ref source, std::size_t start, std::uint8_t first, std::size_t count) {
        note_gc_write(ref);
        auto& item = list(ref);
        const auto length = static_cast<std::size_t>(item.array.head.count);
        const auto end = length + count;
        if (end > item.capacity) grow(item, end);
        annotate_list(item, length, end);
        auto* dest = item.array.data + length;
        dest[0] = first;
        const auto* bytes = kind(source) == EntryKind::List
            ? list(source).array.data : reinterpret_cast<const unsigned char*>(text(source).data());
        std::memmove(dest + 1, bytes + start + 1, count - 1);
        item.array.head.count = end;
        item.version += count;
    }

    // Removes the `words` words that start at word `first` (one aggregate
    // element); later words move down and the version rises by one.
    void remove_words(Ref ref, std::size_t first, std::size_t words) {
        note_gc_write(ref);
        auto& item = list(ref);
        const auto after = static_cast<std::size_t>(item.array.head.count) - first - words;
        if (after != 0) std::memmove(item.array.data + first * 8, item.array.data + (first + words) * 8, after * 8);
        annotate_list(item, item.array.head.count, item.array.head.count - words);
        item.array.head.count -= words;
        ++item.version;
    }

    // Removes element `index` (below length()); later elements move down.
    void remove(Ref ref, std::size_t index) {
        note_gc_write(ref);
        auto& item = list(ref);
        const auto w = static_cast<std::size_t>(item.array.head.widths.storage);
        const auto after = static_cast<std::size_t>(item.array.head.count) - index - 1;
        if (after != 0) std::memmove(item.array.data + index * w, item.array.data + (index + 1) * w, after * w);
        annotate_list(item, item.array.head.count, item.array.head.count - 1);
        --item.array.head.count;
        ++item.version;
    }

    // Increments the version of a list alone. For the shadow oracle's
    // self-test; no state operation calls it.
    void advance_version(Ref ref) { note_gc_write(ref); ++list(ref).version; }

    // --- Identity -------------------------------------------------------

    // The class identity number of an object, or zero while none has been
    // requested. Zero for any other entry.
    std::uint64_t identity(Ref ref) const {
        return ref.entry_->kind == EntryKind::Object ? object(ref).identity : 0;
    }

    // The last identity number assigned; zero before the first.
    std::uint64_t last_identity() const { return last_identity_; }

    // The identity number of an object, assigning the next one on the first
    // request.
    std::uint64_t ensure_identity(Ref ref) {
        auto& item = object(ref);
        if (item.identity == 0) {
            note_gc_write(ref);
            item.identity = ++last_identity_;
        }
        return item.identity;
    }

    // --- Allocation and freeing -----------------------------------------
    //
    // These store an entry under handle last_handle() + 1 and return that
    // handle. They never collect and check no limit: the executor checks the
    // handle, text, and cell limits and runs any collection first, with the
    // new entry's references rooted, and then counts cells(ref) as live.

    // An object of `fields` fields, none initialized.
    std::uint64_t create_object(std::uint32_t layout, std::size_t fields) {
        reserve_handle();
        return store_new(&new_object(layout, fields)->head);
    }

    // An object holding `fields`, all initialized.
    std::uint64_t create_object(std::uint32_t layout, std::span<const std::uint64_t> fields) {
        reserve_handle();
        auto* item = new_object(layout, fields.size());
        set_all_field_flags(*item);
        if (!fields.empty()) std::memcpy(field_words(*item), fields.data(), fields.size() * 8);
        return store_new(&item->head);
    }

    // Allocates a canonical header/handle and adopts the exact initialized
    // worker buffer. If allocation fails, the caller still owns the parcel.
    std::uint64_t adopt_wide_array(FinalizedWideArray&& array) {
        if (array.words().empty()) throw std::invalid_argument("empty or consumed wide array parcel");
        reserve_handle();
        auto* item = new (blocks_.allocate(sizeof(ArrayEntry))) ArrayEntry{};
        item->head = {EntryKind::Array, adopted_wide_flag, {{ElementWidth::W8, ElementWidth::W8}},
                      array.type_, array.count_};
        item->data = reinterpret_cast<unsigned char*>(array.data_.release());
        return store_new(&item->head);
    }

    // An array or list holding `elements`.
    std::uint64_t create_collection(EntryKind kind, std::uint32_t type, ElementWidth width,
                                    std::span<const std::uint64_t> elements) {
        std::uint64_t any = 0;
        if (width != ElementWidth::W8) {
            for (const auto bits : elements) any |= bits;
        }
        const auto storage = fits(any, width) ? width : ElementWidth::W8;
        reserve_handle();
        auto* item = new_collection(kind, type, width, storage, elements.size());
        copy_elements(item, elements);
        return store_new(&item->head);
    }

    // An array or list of one-byte elements holding `bytes`: the entry that
    // create_collection makes of the same elements.
    std::uint64_t create_byte_collection(EntryKind kind, std::uint32_t type, std::string_view bytes) {
        reserve_handle();
        auto* item = new_collection(kind, type, ElementWidth::W1, ElementWidth::W1, bytes.size());
        if (!bytes.empty()) std::memcpy(item->data, bytes.data(), bytes.size());
        return store_new(&item->head);
    }

    // An array or list of `length` copies of `fill`.
    std::uint64_t create_filled(EntryKind kind, std::uint32_t type, ElementWidth width, std::size_t length,
                                std::uint64_t fill) {
        const auto storage = length == 0 || fits(fill, width) ? width : ElementWidth::W8;
        reserve_handle();
        auto* item = new_collection(kind, type, width, storage, length);
        const auto s = static_cast<std::size_t>(storage);
        if (storage == ElementWidth::W1 || fill == 0) {
            if (length != 0) std::memset(item->data, static_cast<int>(fill & 0xffU), length * s);
        } else {
            for (std::size_t i = 0; i < length; ++i) store(fill, item->data + i * s, storage);
        }
        return store_new(&item->head);
    }

    // A collection of `length` aggregate elements (NVR 1.7), each a copy of
    // `words`: length * words.size() eight-byte words, element-major.
    std::uint64_t create_repeated(EntryKind kind, std::uint32_t type, std::size_t length,
                                  std::span<const std::uint64_t> words) {
        const auto count = detail::allocation_bytes(length, words.size());
        reserve_handle();
        auto* item = new_collection(kind, type, ElementWidth::W8, ElementWidth::W8, count);
        auto* out = reinterpret_cast<std::uint64_t*>(item->data);
        for (std::size_t i = 0; i < length; ++i) {
            std::memcpy(out + i * words.size(), words.data(), words.size() * 8);
        }
        return store_new(&item->head);
    }

    // A text or bytes entry holding `bytes`.
    std::uint64_t create_text(EntryKind kind, std::uint32_t type, std::string_view bytes) {
        reserve_handle();
        auto* item = new (blocks_.allocate(inline_bytes(bytes.size(), ElementWidth::W1))) ArrayEntry{};
        item->head = {kind, inline_flag, {{ElementWidth::W1, ElementWidth::W1}}, type, bytes.size()};
        item->data = reinterpret_cast<unsigned char*>(item + 1);
        if (!bytes.empty()) std::memcpy(item->data, bytes.data(), bytes.size());
        ++text_counters_.allocations;
        text_counters_.bytes_copied += bytes.size();
        return store_new(&item->head);
    }

    // A large text's final block can hold its snapshot across a collection.
    // No pooled block, handle or page is reserved during the check. A failed
    // check or handle reservation releases the unpublished block.
    template <class Check>
    std::uint64_t create_large_text(std::uint32_t type, std::string_view bytes, Check check) {
        const auto size = inline_bytes(bytes.size(), ElementWidth::W1);
        if (size <= Blocks::largest) throw std::logic_error("expected an unpooled text block");
        std::unique_ptr<void, decltype(&std::free)> block(detail::allocate_unpooled(size), &std::free);
        auto* item = new (block.get()) ArrayEntry{};
        item->head = {EntryKind::Text, inline_flag, {{ElementWidth::W1, ElementWidth::W1}}, type, bytes.size()};
        item->data = reinterpret_cast<unsigned char*>(item + 1);
        std::memcpy(item->data, bytes.data(), bytes.size());
        check();
        reserve_handle();
        if (blocks_.reserve_enabled_) ++blocks_.stats_.large_blocks;
        ++text_counters_.allocations;
        text_counters_.bytes_copied += item->head.count;
        block.release();
        return store_new(&item->head);
    }

    // A text entry of `total` bytes holding `parts` in order, the sum of
    // whose sizes is `total`: one block of the final length, each part's
    // bytes copied once into place (ConcatText, NVR 1.9). The parts may be
    // views of live entries: allocating a block never moves an entry.
    std::uint64_t create_text_parts(std::uint32_t type, std::size_t total, std::span<const std::string_view> parts) {
        reserve_handle();
        auto* item = new (blocks_.allocate(inline_bytes(total, ElementWidth::W1))) ArrayEntry{};
        item->head = {EntryKind::Text, inline_flag, {{ElementWidth::W1, ElementWidth::W1}}, type, total};
        item->data = reinterpret_cast<unsigned char*>(item + 1);
        std::size_t at = 0;
        for (const auto part : parts) {
            if (!part.empty()) std::memcpy(item->data + at, part.data(), part.size());
            at += part.size();
        }
        ++text_counters_.allocations;
        text_counters_.bytes_copied += total;
        return store_new(&item->head);
    }

    // Fast non-throwing inline-pool allocation of a text or bytes entry when
    // the handle page and pool block are already available; returns 0 without
    // modifying the heap otherwise.
    NEURA_HEAP_INLINE std::uint64_t try_fast_create_text(EntryKind kind, std::uint32_t type, std::size_t length,
                                                         unsigned char*& out_data) noexcept {
        const auto bytes = sizeof(ArrayEntry) + length;
        if (bytes < length) return 0;
        const auto h = blocks_.native.last + 1;
        const auto page_idx = h >> page_bits;
        if (page_idx >= pages_.size() || !pages_[page_idx]) return 0;
        void* block = blocks_.try_allocate_fast(bytes);
        if (!block) return 0;
        auto* item = new (block) ArrayEntry{};
        const auto flags = static_cast<std::uint8_t>(inline_flag | (track_gc_writes_ ? gc_dirty_flag : 0));
        item->head = {kind, flags, {{ElementWidth::W1, ElementWidth::W1}}, type, length};
        item->data = reinterpret_cast<unsigned char*>(item + 1);
        out_data = item->data;
        auto& stored = *pages_[page_idx];
        stored.entries[h & page_mask] = &item->head;
#ifndef NEURA_WASM_RUNTIME
        if (track_gc_writes_) stored.charge += Page::contribution(&item->head);
#endif
        stored.enter(&item->head);
        blocks_.native.last = h;
        ++text_counters_.allocations;
        text_counters_.bytes_copied += length;
        return h;
    }

    // TextFromUtf8 allocates the text before its two-field result. Check
    // that the result will still fit before taking the text block, so a
    // miss leaves even the free lists and bump ranges unchanged. The owner
    // checked both cell and handle limits before calling.
    std::uint64_t try_fast_utf8_result(std::uint32_t layout, std::uint32_t type, std::string_view bytes,
                                       bool valid) noexcept {
        const auto page = (blocks_.native.last + 2) >> page_bits;
        if (page >= pages_.size() || !pages_[page] || bytes.size() > Blocks::largest - sizeof(ArrayEntry)) return 0;
        const auto result_size = object_bytes(2);
        if (!blocks_.can_allocate_fast_after(sizeof(ArrayEntry) + bytes.size(), result_size)) return 0;
        unsigned char* out = nullptr;
        const auto text = try_fast_create_text(EntryKind::Text, type, bytes.size(), out);
        if (!text) return 0;
        if (!bytes.empty()) std::memcpy(out, bytes.data(), bytes.size());
        auto* item = new (blocks_.try_allocate_fast(result_size)) ObjectEntry{};
        item->head = {EntryKind::Object, 0, {.initialized = {3, 0}}, layout, 2};
        field_words(*item)[0] = valid;
        field_words(*item)[1] = text;
        return store_new(&item->head);
    }

    // Allocate a short literal only if the page and all blocks are ready.
    // The list header has its own class, so taking the data block cannot
    // consume its last block. Widening stays on the ordinary path.
    std::uint64_t try_fast_create_collection(EntryKind kind, std::uint32_t type, ElementWidth width,
                                             std::span<const std::uint64_t> values) noexcept {
        const auto h = blocks_.native.last + 1;
        const auto page = h >> page_bits;
        const auto size = static_cast<std::size_t>(width);
        if (page >= pages_.size() || !pages_[page] || values.size() > (Blocks::largest - sizeof(ArrayEntry)) / size)
            return 0;
        if (width != ElementWidth::W8) {
            for (const auto value : values) if (!fits(value, width)) return 0;
        }
        const auto bytes = values.size() * size;
        ArrayEntry* result = nullptr;
        if (kind == EntryKind::List) {
            if (!blocks_.can_allocate_in(Blocks::list_class)) return 0;
            auto* data = bytes ? static_cast<unsigned char*>(blocks_.try_allocate_fast(bytes)) : blocks_.empty_block();
            if (!data) return 0;
            auto* item = new (blocks_.try_allocate_in(Blocks::list_class)) ListEntry{};
            item->capacity = bytes ? Blocks::usable(bytes) / size : 0;
            item->array.data = data;
            item->array.head = {kind, 0, {{width, width}}, type, values.size()};
            annotate_list(*item, item->capacity, values.size());
            result = &item->array;
        } else {
            void* block = blocks_.try_allocate_fast(sizeof(ArrayEntry) + bytes);
            if (!block) return 0;
            result = new (block) ArrayEntry{};
            result->head = {kind, inline_flag, {{width, width}}, type, values.size()};
            result->data = reinterpret_cast<unsigned char*>(result + 1);
        }
        copy_elements(result, values);
        return store_new(&result->head);
    }

    // create_byte_collection of a list, and with `outcome` the object of
    // `layout` that holds the two words and the list after it. All blocks and
    // the page of the last handle are asked for before the first is taken:
    // 0, and nothing changed, when one is not at hand.
    std::uint64_t try_fast_create_byte_list(std::uint32_t type, std::string_view bytes) noexcept {
        return next_page_exists() && can_create_byte_list(bytes.size()) ? new_byte_list(type, bytes) : 0;
    }
    std::uint64_t try_fast_byte_list_outcome(std::uint32_t layout, std::uint32_t type, std::string_view bytes,
                                             std::uint64_t status, std::uint64_t offset) noexcept {
        const auto page = (blocks_.native.last + 2) >> page_bits;
        const auto size = object_bytes(3);
        if (page >= pages_.size() || !pages_[page] || !can_create_byte_list(bytes.size()) ||
            !(bytes.empty() ? blocks_.can_allocate_fast(size) : blocks_.can_allocate_fast_after(bytes.size(), size))) {
            return 0;
        }
        const auto list = new_byte_list(type, bytes);
        auto* item = new (blocks_.try_allocate_fast(size)) ObjectEntry{};
        item->head = {EntryKind::Object, 0, {.initialized = {7, 0}}, layout, 3};
        field_words(*item)[0] = status;
        field_words(*item)[1] = offset;
        field_words(*item)[2] = list;
        return store_new(&item->head);
    }

    // create_object and create_collection of an array when the handle's page
    // and a block for the entry are at hand, so that they cannot fail; 0, and
    // nothing changed, when not.
    std::uint64_t try_fast_create_object(std::uint32_t layout, std::size_t fields) noexcept {
        if (!next_page_exists() || fields > allocator_largest() / 8 || !blocks_.can_allocate_fast(object_bytes(fields)))
            return 0;
        return create_object(layout, fields);
    }
    std::uint64_t try_fast_create_array(std::uint32_t type, ElementWidth width,
                                        std::span<const std::uint64_t> elements) noexcept {
        // Of the widest storage: a value may need it.
        if (!next_page_exists() || elements.size() > allocator_largest() / 8 ||
            !blocks_.can_allocate_fast(inline_bytes(elements.size(), ElementWidth::W8)) ||
            !blocks_.can_allocate_fast(inline_bytes(elements.size(), width))) {
            return 0;
        }
        return create_collection(EntryKind::Array, type, width, elements);
    }

    // Test-only counts of the text and bytes entries the heap has created
    // and the payload bytes copied into them. Tests read them through
    // RunResult to prove that a string chain allocates once; no output
    // (statistics, profiles, traces) shows them.
    struct TextCounters {
        std::uint64_t allocations = 0;
        std::uint64_t bytes_copied = 0;
    };
    static_assert(offsetof(TextCounters, bytes_copied) == 8);
    const TextCounters& text_counters() const { return text_counters_; }
    // Where native code adds to the counters: entries, then bytes.
    std::uint64_t* native_text_counters() noexcept { return &text_counters_.allocations; }

    // The last page can contain both permanent entries and entries
    // made by the run. Save its subtotal along with the handle, so that
    // resetting the page need not read every temporary entry's header.
    struct Watermark {
        std::uint64_t last = 0;
        std::uint64_t counts = 0;
    };
    Watermark watermark() const noexcept {
        const auto last = blocks_.native.last;
        const auto page = static_cast<std::size_t>(last >> page_bits);
        return {last, page < pages_.size() && pages_[page] ? pages_[page]->counts : 0};
    }

#ifndef NEURA_WASM_RUNTIME
    // An execution that reuses its initial heap without collecting can
    // usually fit each size class in one bump range. Save those ranges
    // at the watermark. A free list cannot be saved this way: a later
    // allocation can overwrite the links in its blocks.
    void save_pool_for_reuse() noexcept {
        const auto& pool = blocks_.native;
        if (!Blocks::native_pool || track_gc_writes_ || std::ranges::any_of(pool.free, [](void* p) { return p; })) return;
        blocks_.saved_.reset(new (std::nothrow) NativeAllocator(pool));
    }
#endif

    // Release every handle assigned since the watermark. The entries
    // through it must be unchanged, with no aliases, identities or
    // background collections in flight.
    void reset_above(Watermark kept, TextCounters baseline) noexcept {
        const auto keep_through = kept.last;
        const auto last = blocks_.native.last;
        const auto keep_page = static_cast<std::size_t>(keep_through >> page_bits);
        const auto last_page = static_cast<std::size_t>(last >> page_bits);
        bool gap = false;
        bool release = last > keep_through;
#ifndef NEURA_WASM_RUNTIME
        if (release && blocks_.saved_ && rewind_pool(kept, keep_page, last_page)) release = false;
#endif
        if (release) {
            Blocks::FreeChain freed{blocks_};
            for (std::size_t page = keep_page; page <= last_page && page < pages_.size(); ++page) {
                auto* stored = pages_[page];
                if (!stored) {
                    gap = true;
                    continue;
                }
                const std::size_t begin = page == keep_page ? static_cast<std::size_t>((keep_through & page_mask) + 1) : 0;
                const std::size_t end = page == last_page ? static_cast<std::size_t>((last & page_mask) + 1) : page_size;
#ifndef NEURA_WASM_RUNTIME
                stored->marks.fill(0);
                stored->marked = 0;
                // As in sweep_page_unread, only a list can own a second
                // block on a regular page. Tracked pages also need their
                // charge adjusted for each entry.
                if (Blocks::pooled && !stored->irregular && !widened_array_ && !track_gc_writes_) {
                    for (std::size_t index = begin; index < end; ++index) {
                        auto* item = stored->entries[index];
                        if (item && !freed.add_entry(item)) {
                            dispose(item, [&](void* block, std::size_t bytes) { freed.add(block, bytes); });
                        }
                    }
                    std::fill(stored->entries + begin, stored->entries + end, nullptr);
                    stored->counts = page == keep_page ? kept.counts : 0;
                    continue;
                }
#endif
                for (std::size_t index = begin; index < end; ++index) {
                    if (auto* item = stored->entries[index]) {
                        if (track_gc_writes_) stored->forget(item);
                        stored->leave(item);
                        dispose(std::exchange(stored->entries[index], nullptr),
                                [&](void* block, std::size_t bytes) { freed.add(block, bytes); });
                    }
                }
            }
            blocks_.native.last = keep_through;
        }
        // Up to 16 empty pages are kept for the next run. Every page must be
        // listed once and in order when its handles are assigned again, so no
        // page is kept above one that is gone: none at all when the run itself
        // released a page, whether live_pages_ still has its index or not. (A
        // page gone below keep_page does not matter: its handles do not return.)
        if (gap || last_page > keep_page + 16) {
            const auto keep = gap ? keep_page : keep_page + 16;
            for (const auto page : live_pages_) {
                if (page > keep) recycle_page(std::exchange(pages_[page], nullptr));
            }
            compact_pages();
        }
        clear_old_gen_dirty();
        storage_revision_ = 0;
        swept_pages_ = 0;
        text_counters_ = baseline;
    }

    // The entry a Builder holds. The builder is consumed.
    std::uint64_t create(Builder&& built);

    // A storage handle keeps the allocation alive independently of the
    // original handle. This is used only for Cell pointer storage, never for
    // region entries. Every handle of one allocation resolves to the same
    // physical data while live, so existing checked field operations
    // preserve direct aliases.
    //
    // Retaining an original handle always reserves a fresh storage handle,
    // and retaining a storage handle returns it. Handle consumption is then
    // a function of the program's retains alone, never of whether a
    // collection has swept an earlier storage handle.
    std::uint64_t retained_storage(std::uint64_t handle) const { return is_storage_handle(handle) ? handle : 0; }

    bool is_storage_handle(std::uint64_t handle) const {
        const auto alias = storage_aliases_.find(handle);
        return alias != storage_aliases_.end() && alias->second.storage;
    }

    std::uint64_t retain_storage(std::uint64_t handle, Ref ref) {
        if (is_storage_handle(handle)) return handle;
        reserve_handle();
        const auto storage = last_handle() + 1;
        const auto known = storage_aliases_.find(handle);
        const auto group = known != storage_aliases_.end() ? known->second.group : handle;
        auto& members = storage_groups_[group];
        const auto rollback = [&] {
            std::erase(members, storage);
            if (known == storage_aliases_.end()) {
                std::erase(members, handle);
                storage_aliases_.erase(handle);
            }
            storage_aliases_.erase(storage);
            if (members.empty()) storage_groups_.erase(group);
        };
        try {
            if (known == storage_aliases_.end()) {
                storage_aliases_.emplace(handle, StorageAlias{group, false, false});
                members.push_back(handle);
            }
            storage_aliases_.emplace(storage, StorageAlias{group, true, false});
            members.push_back(storage);
        } catch (...) {
            rollback();
            throw;
        }
        // All fallible reservation/bookkeeping is finished; store_new
        // cannot fail. Revoke this physical backing before the new name
        // enters the handle table, not after the alias escapes to a frame.
        ++storage_revision_; // Each publication consumes a unique handle.
        old_writes_.dirty = 1;
        ref.entry_->flags |= published_storage_flag;
        return store_new(ref.entry_);
    }

    std::uint64_t cells_released_by(std::uint64_t handle, Ref ref) const {
        return shared_handle(handle) ? 0 : cells(ref);
    }

    // Clears the storage flag of a storage handle and leaves its group as it
    // is. Only for the tier shadow's perturbation tests: the heap stays safe
    // to collect and release, but check() reports the handle.
    void forget_storage_flag_for_test(std::uint64_t handle) {
        if (const auto alias = storage_aliases_.find(handle); alias != storage_aliases_.end())
            alias->second.storage = false;
    }

    // The handles of one retained allocation, original first, then each
    // storage handle in the order retained; each is live. For checks and
    // tests.
    std::vector<std::uint64_t> storage_group(std::uint64_t handle) const {
        const auto alias = storage_aliases_.find(handle);
        if (alias == storage_aliases_.end()) return {};
        return storage_groups_.at(alias->second.group);
    }

    // Frees a live handle. The executor has subtracted cells_released_by()
    // and released any scheduler record of the handle first.
    void free(std::uint64_t handle) {
        const auto page = handle >> page_bits;
        auto& stored = pages_[page];
        auto& item = stored->entries[handle & page_mask];
        if ((item->flags & old_gen_flag) != 0) {
            if (old_free_is_write_) old_writes_.dirty = 1;
        } else if (old_writes_.next != old_log_.get()) {
            // Removing the last logged entry must not hide the free from
            // a collector that requires an exact old generation.
            const auto end = std::remove(old_log_.get(), old_writes_.next, item);
            if (old_free_is_write_ && end != old_writes_.next) old_writes_.dirty = 1;
            old_writes_.next = end;
        }
        if (track_gc_writes_) stored->forget(item);
        stored->leave(item);
        drop_handle(handle, std::exchange(item, nullptr));
        if (stored->live() == 0 && page < ((blocks_.native.last + 1) >> page_bits)) {
            recycle_page(std::exchange(stored, nullptr));
            release_flat_pages(static_cast<std::size_t>(page), static_cast<std::size_t>(page) + 1);
            // The page's index stays in live_pages_ until it is compacted,
            // once at least half of the list is released pages.
            if (++released_pages_ * 2 > live_pages_.size()) compact_pages();
        }
    }

    // --- Collection -----------------------------------------------------

    // Marks a live entry; true when it was not marked before.
    bool mark(Ref ref) noexcept {
        if ((ref.entry_->flags & marked_flag) != 0) return false;
        ref.entry_->flags |= marked_flag;
        return true;
    }

    bool has_storage_aliases() const { return !storage_aliases_.empty(); }

    // This entry has ever been published through retained storage. It is
    // marked on the backing, not the numerical handle, and never regains
    // eligibility by collecting an alias. This negative check is not proof
    // of language-level exclusivity.
    bool has_published_storage(Ref ref) const noexcept {
        return (ref.entry_->flags & published_storage_flag) != 0;
    }

    // Handles sharing an entry have distinct roots. The ordinary mark bit
    // is sufficient for all storage that has only one live handle.
    bool mark(std::uint64_t handle, Ref ref) {
        if (shared_handle(handle)) return !std::exchange(storage_aliases_.at(handle).marked, true);
        return mark(ref);
    }

    bool marked(Ref ref) const { return (ref.entry_->flags & marked_flag) != 0; }
    // What a survivor that becomes old carries: in the collection that ends
    // an incremental mark, it counts as marked and visited.
    static constexpr std::uint8_t promoted_flags(bool marked) {
        return marked ? static_cast<std::uint8_t>(old_gen_flag | marked_flag | gc_scanned_flag) : old_gen_flag;
    }
    bool scanned(Ref ref) const noexcept { return (ref.entry_->flags & gc_scanned_flag) != 0; }
    void set_scanned(Ref ref) noexcept { ref.entry_->flags |= gc_scanned_flag; }
    bool marked(std::uint64_t handle, Ref ref) const {
        return shared_handle(handle) ? storage_aliases_.at(handle).marked : marked(ref);
    }

#ifndef NEURA_WASM_RUNTIME
    static constexpr std::uint64_t max_serial_verified_cut_handles=4096;

    // Private diagnostic only: the single Heap owner has already marked
    // the current safepoint serially and is still between mark and sweep.
    // The complete canonical mask is the authority. Merely holding a
    // copied result or a frontier ID is not sufficient to install anything.
    bool reinstall_serial_verified_cut(std::uint64_t frontier,std::span<const std::uint32_t> candidate) noexcept {
        if (!frontier || frontier!=last_handle() || frontier>max_serial_verified_cut_handles ||
            candidate.size()>frontier || has_storage_aliases()) return false;

        // Bounded preflight with no mark writes. Physical pointers never
        // leave this owner, and no allocation, callback or reclaim occurs
        // between this read pass and the infallible installation pass.
        std::array<Ref,max_serial_verified_cut_handles> plan{};
        std::size_t used=0;
        for (auto handle=next_live(0);handle;handle=next_live(handle)) {
            const auto item=find(handle);
            if (!item || has_published_storage(item)) return false;
            switch (kind(item)) {
            case EntryKind::Object: case EntryKind::Array:
            case EntryKind::Text: case EntryKind::Bytes: break;
            default: return false;
            }
            if (marked(item)) {
                if (used==candidate.size() || candidate[used]!=handle) return false;
                plan[used++]=item;
            }
        }
        // Whole ordered equality rejects omitted or additional marks,
        // duplicates, stale/tombstoned names and unissued handles.
        if (used!=candidate.size()) return false;
        for (std::size_t i=0;i<used;++i)
            plan[i].entry_->flags&=static_cast<std::uint8_t>(~marked_flag);
        for (std::size_t i=0;i<used;++i)
            plan[i].entry_->flags|=marked_flag;
        return true;
    }

    static constexpr std::size_t max_rooted_cut_nodes=64,max_rooted_cut_edges=16,max_rooted_cut_roots=1024;

    // The sole canonical Heap owner validates a bounded copied candidate
    // at an exclusive safepoint. The edge callback must be the read-only
    // canonical typed visitor; it may not allocate in or change Heap state.
    // No ordinary mark bit is consulted as a reachability witness.
    template<class Edges>
    bool install_rooted_closure_cut(std::uint64_t frontier,std::span<const std::uint32_t> discovery,
                                    std::span<const std::uint32_t> roots,Edges&& visit_edges) {
        if (!frontier || frontier!=last_handle() || frontier>max_serial_verified_cut_handles ||
            discovery.size()>max_rooted_cut_nodes || roots.size()>max_rooted_cut_roots ||
            has_storage_aliases()) return false;
        for (auto handle=next_live(0);handle;handle=next_live(handle)) {
            const auto ref=find(handle);
            if (!ref || marked(ref) || has_published_storage(ref)) return false;
            switch (kind(ref)) {
            case EntryKind::Object: case EntryKind::Array:
                if (length(ref)>max_rooted_cut_edges) return false;
                break;
            case EntryKind::Text: case EntryKind::Bytes: break;
            default: return false;
            }
        }

        constexpr std::uint8_t member=1,rooted=2;
        std::array<std::uint8_t,max_serial_verified_cut_handles+1> state{};
        std::array<Ref,max_rooted_cut_nodes> plan{};
        for (std::size_t at=0;at<discovery.size();++at) {
            const auto id=discovery[at];
            if (!id || id>frontier || state[id]) return false;
            plan[at]=find(id);
            if (!plan[at]) return false; // A result itself may not name a tombstone.
            state[id]=member;
        }

        bool valid=true;
        const auto visit=[&](std::uint64_t id) {
            if (!valid || !id) return;
            if (id>frontier) { valid=false; return; }
            if (!find(id)) return; // As in the ordinary marker, nil and stale edges are not live.
            if (!(state[id]&member)) { valid=false; return; }
            state[id]|=rooted;
        };
        for (auto root:roots) visit(root);
        if (!valid) return false;
        for (std::size_t at=0;at<discovery.size();++at) {
            // Every declared node must itself have been reached from a
            // true root or an earlier real edge. Closure alone would
            // accept unrelated nodes and even disconnected cycles.
            if (!(state[discovery[at]]&rooted)) return false;
            std::size_t edges=0;
            visit_edges(plan[at],[&](std::uint64_t target) {
                if (++edges>max_rooted_cut_edges) valid=false;
                else visit(target);
            });
            if (!valid) return false;
        }
        // Full proof before first mark write. No allocation, callback,
        // exception, or Heap ownership transfer after this point.
        for (std::size_t at=0;at<discovery.size();++at) plan[at].entry_->flags|=marked_flag;
        return true;
    }
#endif

    // Region entries (NVR 1.7): an entry a storage region owns carries the
    // flag, which native code reads (flags_offset) to send its appends to the
    // reference path, where they count stack cells.
    static constexpr std::uint8_t region_entry_flag() { return region_flag; }
    void set_region(Ref ref) { note_gc_write(ref); ref.entry_->flags |= region_flag; }
    bool in_region(Ref ref) const { return (ref.entry_->flags & region_flag) != 0; }

    // Calls `visit(bits)` for each field of an object at a position in
    // `positions` (ascending) that is initialized: the reference fields of
    // its layout, as the executor's trace plan lists them.
    template <typename Visit>
    void visit_fields(Ref ref, std::span<const std::size_t> positions, Visit&& visit) const {
        const auto& item = object(ref);
        const auto* fields = field_words(item);
        const FieldFlags flags(item);
        for (const auto field : positions) {
            if (flags[field]) visit(fields[field]);
        }
    }

    // Calls `visit(bits)` for each element of an array or list, in order.
    template <typename Visit>
    void visit_elements(Ref ref, Visit&& visit) const {
        const auto& item = sequence(ref);
        if (text_like(item.head.kind)) return;
        const auto count = static_cast<std::size_t>(item.head.count);
        const auto storage = item.head.widths.storage;
        const auto s = static_cast<std::size_t>(storage);
        for (std::size_t i = 0; i < count; ++i) visit(load(item.data + i * s, storage));
    }

    // As visit_fields(), from the last position to the first.
    template <typename Visit>
    void visit_fields_reverse(Ref ref, std::span<const std::size_t> positions, Visit&& visit) const {
        const auto& item = object(ref);
        const auto* fields = field_words(item);
        const FieldFlags flags(item);
        for (auto at = positions.size(); at-- > 0;) {
            const auto field = positions[at];
            if (flags[field]) visit(fields[field]);
        }
    }

    // For a collection of aggregates (NVR 1.7), whose entry holds `stride`
    // words per element: calls `visit(bits)` for the words at the ascending
    // `positions` within each element, from the last element to the first and
    // within an element from the last position to the first.
    template <typename Visit>
    void visit_components_reverse(Ref ref, std::size_t stride, std::span<const std::size_t> positions,
                                  Visit&& visit) const {
        const auto& item = sequence(ref);
        const auto elements = static_cast<std::size_t>(item.head.count) / stride;
        const auto s = static_cast<std::size_t>(item.head.widths.storage);
        for (auto element = elements; element-- > 0;) {
            for (auto at = positions.size(); at-- > 0;) {
                visit(load(item.data + (element * stride + positions[at]) * s, item.head.widths.storage));
            }
        }
    }

    // As visit_elements(), from the last element to the first.
    template <typename Visit>
    void visit_elements_reverse(Ref ref, Visit&& visit) const {
        const auto& item = sequence(ref);
        if (text_like(item.head.kind)) return;
        const auto count = static_cast<std::size_t>(item.head.count);
        const auto storage = item.head.widths.storage;
        const auto s = static_cast<std::size_t>(storage);
        for (auto i = count; i-- > 0;) visit(load(item.data + i * s, storage));
    }

    // Ends a collection: in handle order, clears the mark of every marked
    // entry and, for every unmarked one, calls `dropped(handle, cells)` and
    // frees it. `dropped` must not use the heap. Returns the physical bytes
    // handed to the optional helper after the handles were invalidated.
    template <typename Dropped>
    std::size_t sweep(Dropped&& dropped, bool background_release = false) {
        return sweep_with_release(dropped,background_release,false,0);
    }

    // Full sweep that sets `old_gen_flag` on surviving entries with
    // `handle <= arm_old_frontier` and clears it on entries above it.
    template <typename Dropped>
    std::size_t sweep_arm_old(Dropped&& dropped, std::uint64_t arm_old_frontier, bool background_release = false) {
        return sweep_with_release(dropped, background_release, false, arm_old_frontier);
    }

    // Minor sweep over handles strictly above `frontier`, leaving all old-gen
    // entries (<= frontier) untouched. Requires !has_storage_aliases().
    // Whether the eight slots from `slots` on are all empty. A swept page of
    // a heap that churns is mostly empty slots, and a sweep reads them in
    // groups; page_size is a multiple of eight.
    static bool empty_group(Entry* const* slots) noexcept {
        static_assert(page_size % 8 == 0);
        return (reinterpret_cast<std::uintptr_t>(slots[0]) | reinterpret_cast<std::uintptr_t>(slots[1]) |
                reinterpret_cast<std::uintptr_t>(slots[2]) | reinterpret_cast<std::uintptr_t>(slots[3]) |
                reinterpret_cast<std::uintptr_t>(slots[4]) | reinterpret_cast<std::uintptr_t>(slots[5]) |
                reinterpret_cast<std::uintptr_t>(slots[6]) | reinterpret_cast<std::uintptr_t>(slots[7])) == 0;
    }

    // Each survivor is left with the flags of `promote`: with
    // promoted_flags(), an old entry, and the caller moves its frontier to the
    // last handle.
    // How many slots ahead sweep_young starts reading an entry.
    static constexpr std::size_t sweep_prefetch = 24;

    template <typename Dropped>
    void sweep_young(std::uint64_t frontier, Dropped&& dropped, std::uint8_t promote = 0) {
        const auto first_page = static_cast<std::size_t>(frontier >> page_bits);
        const auto first_index = static_cast<std::size_t>(frontier & page_mask) + 1;
        const auto last_page = static_cast<std::size_t>(blocks_.native.last >> page_bits);
        const auto seal_page = static_cast<std::size_t>((blocks_.native.last + 1) >> page_bits);
        const auto start_it = std::lower_bound(live_pages_.begin(), live_pages_.end(), first_page);
        std::size_t kept = static_cast<std::size_t>(start_it - live_pages_.begin());
        swept_pages_ = 0;
        DeadFlatRun dead_flat{this};
        Blocks::FreeChain freed{blocks_};
        const auto survives = [&](std::size_t, std::uint8_t f) {
            return static_cast<std::uint8_t>((f & ~marked_flag) | promote);
        };
        for (std::size_t at = kept; at < live_pages_.size(); ++at) {
            const auto page = live_pages_[at];
            auto& stored = pages_[page];
            if (!stored) continue;
            if (page > last_page) {
                live_pages_[kept++] = page;
                continue;
            }
            ++swept_pages_;
            const std::size_t begin = (page == first_page) ? first_index : 0;
            const auto cells = sweep_page_entries(*stored, begin, freed, survives, [](std::size_t, std::uint64_t) {});
            if (cells != 0) dropped(static_cast<std::uint64_t>(page) << page_bits, cells);
            if (stored->live() == 0 && page < seal_page) {
                recycle_page(std::exchange(stored, nullptr));
                dead_flat.note(page);
                continue;
            }
            live_pages_[kept++] = page;
        }
        dead_flat.flush();
        freed.flush();
        live_pages_.resize(kept);
        // Note: pages below first_page may still hold tombstones from explicit free().
    }

#ifndef NEURA_WASM_RUNTIME
    // --- Collection by page marks ---
    //
    // A collection of an unaliased heap can mark its entries in their pages
    // alone: a bit for the handle, and the entry's part of the page's count
    // (Page::count_of), which marking reads the entry's header for anyway.
    // The sweep then finds how many entries and cells of a page are dead
    // without reading any of them, writes nothing to an entry that stays,
    // and frees a dead one by its address. The header marks take no part;
    // the two kinds never mix in one collection.
    NEURA_HEAP_INLINE bool mark_in_page(std::uint64_t handle, Ref ref) noexcept {
        auto& page = *pages_[handle >> page_bits];
        auto& word = page.marks[(handle & page_mask) >> 6];
        const auto bit = std::uint64_t{1} << (handle & 63U);
        if ((word & bit) != 0) return false;
        word |= bit;
        page.marked += Page::count_of(ref.entry_);
        return true;
    }
    bool marked_in_page(std::uint64_t handle) const noexcept {
        const auto* page = (handle >> page_bits) < pages_.size() ? pages_[handle >> page_bits] : nullptr;
        return page && ((page->marks[(handle & page_mask) >> 6] >> (handle & 63U)) & 1U) != 0;
    }
    // Takes a mark back.
    void unmark_in_page(std::uint64_t handle, Ref ref) noexcept {
        auto& page = *pages_[handle >> page_bits];
        page.marks[(handle & page_mask) >> 6] &= ~(std::uint64_t{1} << (handle & 63U));
        page.marked -= Page::count_of(ref.entry_);
    }
    // Turns the marks in the pages into header marks, for a sweep that goes
    // by those.
    void page_marks_to_entries() noexcept {
        for (const auto index : live_pages_) {
            auto* page = pages_[index];
            if (!page || page->marked == 0) continue;
            page->marked = 0;
            for (std::size_t w = 0; w < page->marks.size(); ++w) {
                for (auto mask = std::exchange(page->marks[w], 0); mask != 0; mask &= mask - 1)
                    page->entries[64 * w + static_cast<std::size_t>(std::countr_zero(mask))]->flags |= marked_flag;
            }
        }
    }

    // Ends a collection by page marks: frees every entry above `frontier`
    // without a mark, and calls dropped(cells) for each page that had one.
    // A minor sweep leaves the flags of the survivors alone; a whole one
    // (`frontier` 0) makes those up to `arm_old_frontier` old and the others
    // young, as sweep_arm_old() does.
    template <typename Dropped>
    void sweep_marked_pages(std::uint64_t frontier, std::uint64_t arm_old_frontier, Dropped&& dropped) {
        const auto first_page = static_cast<std::size_t>(frontier >> page_bits);
        const auto last_page = static_cast<std::size_t>(blocks_.native.last >> page_bits);
        const auto seal_page = static_cast<std::size_t>((blocks_.native.last + 1) >> page_bits);
        const auto start = std::lower_bound(live_pages_.begin(), live_pages_.end(), first_page);
        auto kept = static_cast<std::size_t>(start - live_pages_.begin());
        swept_pages_ = 0;
        DeadFlatRun dead_flat{this};
        Blocks::FreeChain freed{blocks_};
        for (auto at = kept; at < live_pages_.size(); ++at) {
            const auto page = live_pages_[at];
            auto& stored = pages_[page];
            if (!stored) continue;
            if (page > last_page) {
                live_pages_[kept++] = page;
                continue;
            }
            ++swept_pages_;
            const auto base_handle = static_cast<std::uint64_t>(page) << page_bits;
            if (frontier == 0) {
                for_each_mark(*stored, [&](std::size_t index, Entry* item) {
                    if ((base_handle | index) <= arm_old_frontier) item->flags |= old_gen_flag;
                    else item->flags &= static_cast<std::uint8_t>(~old_gen_flag);
                });
            }
            // An old entry on the frontier's page has no mark, and stays.
            const auto cells = frontier != 0 && page == first_page
                ? sweep_page_read(*stored, static_cast<std::size_t>(frontier & page_mask) + 1, freed)
                : (stored->irregular || widened_array_ || !Blocks::pooled ? sweep_page_read(*stored, 0, freed)
                                                                          : sweep_page_unread(*stored, freed));
            if (cells != 0) dropped(cells);
            if (stored->live() == 0 && page < seal_page) {
                recycle_page(std::exchange(stored, nullptr));
                dead_flat.note(page);
                continue;
            }
            live_pages_[kept++] = page;
        }
        dead_flat.flush();
        freed.flush();
        live_pages_.resize(kept);
        if (frontier == 0) released_pages_ = 0;
    }
#endif

    // One slice of the sweep that follows an incremental mark of the entries
    // up to `limit`: visits at most `pages` existing pages from page `next`
    // on (the caller keeps `next`), releases the unmarked entries with
    // handles up to `limit` and clears the mark of the others, or with
    // `keep_marks` leaves it. True when no page with such a handle is left. A released page keeps its index in the
    // page list until that is compacted, as after free(). Unaliased heaps
    // only.
    template <typename Dropped>
    bool sweep_old_slice(std::size_t& next, std::uint64_t limit, std::size_t pages, Dropped&& dropped,
                         bool keep_marks = false) {
        const auto limit_page = static_cast<std::size_t>(limit >> page_bits);
        const auto seal_page = static_cast<std::size_t>((blocks_.native.last + 1) >> page_bits);
        DeadFlatRun dead_flat{this};
        bool done = true;
        for (auto it = std::lower_bound(live_pages_.begin(), live_pages_.end(), next); it != live_pages_.end(); ++it) {
            const auto page = *it;
            if (page > limit_page) break;
            auto& stored = pages_[page];
            if (!stored) continue;
            if (pages == 0) {
                next = page;
                done = false;
                break;
            }
            --pages;
            const std::size_t end = page == limit_page ? static_cast<std::size_t>(limit & page_mask) + 1 : page_size;
            auto* entries = stored->entries;
            const auto base_handle = static_cast<std::uint64_t>(page) << page_bits;
            for (std::size_t index = 0; index < end; ++index) {
                if ((index & 7U) == 0 && index + 8 <= end && empty_group(entries + index)) {
                    index += 7;
                    continue;
                }
                auto* item = entries[index];
                if (!item) continue;
                const auto f = item->flags;
                if ((f & marked_flag) != 0) {
                    if (!keep_marks) item->flags = static_cast<std::uint8_t>(f & ~(marked_flag | gc_scanned_flag));
                    continue;
                }
                dropped(base_handle | index, 1 + item->count);
                // An old entry without its flag is in the log.
                if ((f & old_gen_flag) == 0 && old_writes_.next != old_log_.get())
                    old_writes_.next = std::remove(old_log_.get(), old_writes_.next, item);
                if (track_gc_writes_) stored->forget(item);
                stored->leave(item);
                entries[index] = nullptr;
                release(item, nullptr);
            }
            if (stored->live() == 0 && page < seal_page) {
                recycle_page(std::exchange(stored, nullptr));
                dead_flat.note(page);
                ++released_pages_;
            }
        }
        dead_flat.flush();
        if (done) {
            next = limit_page + 1;
            if (released_pages_ != 0) compact_pages();
        }
        return done;
    }

    // Clears the mark of every entry with a handle up to `limit`: an
    // incremental mark that is given up.
    void clear_marks_through(std::uint64_t limit) noexcept {
        for_each_through(limit, [](std::uint64_t, Ref ref) {
            ref.entry_->flags &= static_cast<std::uint8_t>(~(marked_flag | gc_scanned_flag));
        });
    }

    // Makes every entry with a handle up to `limit` an old entry.
    void flag_old_through(std::uint64_t limit) noexcept {
        for_each_through(limit, [](std::uint64_t, Ref ref) { ref.entry_->flags |= old_gen_flag; });
    }
    // Makes every entry an old one that an incremental mark has marked and
    // visited: the survivors of a whole collection.
    void flag_old_marked() noexcept {
        for_each_through(last_handle(), [](std::uint64_t, Ref ref) {
            ref.entry_->flags |= static_cast<std::uint8_t>(old_gen_flag | marked_flag | gc_scanned_flag);
        });
    }
    // One slice of clearing every mark up to `limit`: at most `pages`
    // existing pages from page `next` on. True when none is left.
    bool clear_marks_slice(std::size_t& next, std::uint64_t limit, std::size_t pages) noexcept {
        const auto limit_page = static_cast<std::size_t>(limit >> page_bits);
        for (auto it = std::lower_bound(live_pages_.begin(), live_pages_.end(), next); it != live_pages_.end(); ++it) {
            const auto page = *it;
            if (page > limit_page) break;
            const auto& stored = pages_[page];
            if (!stored) continue;
            if (pages == 0) {
                next = page;
                return false;
            }
            --pages;
            const std::size_t end = page == limit_page ? static_cast<std::size_t>(limit & page_mask) + 1 : page_size;
            auto* entries = stored->entries;
            for (std::size_t index = 0; index < end; ++index) {
                if (auto* item = entries[index]) item->flags &= static_cast<std::uint8_t>(~(marked_flag | gc_scanned_flag));
            }
        }
        next = limit_page + 1;
        return true;
    }
    std::size_t page_of(std::uint64_t handle) const noexcept { return static_cast<std::size_t>(handle >> page_bits); }

    // Every entry with a handle up to `limit`, in ascending handle order.
    template <typename Visit>
    void for_each_through(std::uint64_t limit, Visit&& visit) const {
        const auto limit_page = static_cast<std::size_t>(limit >> page_bits);
        for (const auto page : live_pages_) {
            if (page > limit_page) break;
            const auto& stored = pages_[page];
            if (!stored) continue;
            const std::size_t end = page == limit_page ? static_cast<std::size_t>(limit & page_mask) + 1 : page_size;
            auto* entries = stored->entries;
            const auto base_handle = static_cast<std::uint64_t>(page) << page_bits;
            for (std::size_t index = 0; index < end; ++index) {
                if (auto* item = entries[index]) visit(base_handle | index, Ref{item});
            }
        }
    }

#ifndef NEURA_WASM_RUNTIME
    // The page mark plane is used for one whole, unaliased trace. Never
    // mix it with header marks or per-name storage marks in the same cut.
    bool mark_page(std::uint64_t id) noexcept {
        auto& word = pages_[id >> page_bits]->marks[(id & page_mask) / 64];
        const auto bit = std::uint64_t{1} << (id % 64);
        if (word & bit) return false;
        word |= bit;
        return true;
    }

    class SweepBatch;
    std::uint64_t sweep_pages(SweepBatch& batch) noexcept;

    // The concurrent collector supplies its own bounded staging batch.
    // This never starts a second worker or delegates logical reclamation.
    template<typename Dropped>
    void sweep_detached(Dropped&& dropped, detail::RetiredBlocks& retired, std::uint64_t arm_old_frontier = 0) {
        sweep_entries(dropped, &retired, false, arm_old_frontier);
    }

    // Still the owner sweep; only independently allocated immutable leaf
    // blocks can cross threads. Do not keep a partial one-shot batch.
    template<typename Dropped>
    std::size_t sweep_detached_immutable(Dropped&& dropped) {
        return sweep_with_release(dropped,true,true,0);
    }

    // Only at execution teardown, not an owner safepoint or slow path.
    std::size_t drain_detached_release() {
        return sweep_reclaimer_ ? sweep_reclaimer_->close_and_drain() : 0;
    }
#endif

private:
    template<typename Dropped>
    std::size_t sweep_with_release(Dropped& dropped, bool background_release, bool immutable_only,
                                   std::uint64_t arm_old_frontier) {
#ifndef NEURA_WASM_RUNTIME
        if (background_release && !reclaimer_unavailable_) {
            if (!sweep_reclaimer_) {
                try {
                    sweep_reclaimer_ = std::make_unique<detail::SweepReclaimer>();
                } catch (const std::bad_alloc&) {
                    reclaimer_unavailable_ = true;
                } catch (const std::system_error&) {
                    reclaimer_unavailable_ = true;
                }
            }
            if (sweep_reclaimer_) {
                sweep_entries(dropped,&sweep_reclaimer_->staging(),immutable_only,arm_old_frontier);
                return sweep_reclaimer_->flush_ready(!immutable_only);
            }
        }
#else
        static_cast<void>(background_release);
        static_cast<void>(immutable_only);
#endif
        sweep_entries(dropped,nullptr,false,arm_old_frontier);
        return 0;
    }

    template <typename Dropped>
    void sweep_entries(Dropped& dropped, detail::RetiredBlocks* retired, bool immutable_only,
                       std::uint64_t arm_old_frontier) {
        // Visits only the pages that exist, in ascending order, and drops
        // the released ones from live_pages_ as it goes.
        std::size_t kept = 0;
        swept_pages_ = 0;
        const bool unaliased = storage_aliases_.empty();
        const auto last_page = static_cast<std::size_t>(blocks_.native.last >> page_bits);
        const auto seal_page = static_cast<std::size_t>((blocks_.native.last + 1) >> page_bits);
        DeadFlatRun dead_flat{this};
        Blocks::FreeChain freed{blocks_};
        for (std::size_t at = 0; at < live_pages_.size(); ++at) {
            const auto page = live_pages_[at];
            auto& stored = pages_[page];
            if (!stored) continue;
            if (page > last_page) {
                live_pages_[kept++] = page;
                continue;
            }
            ++swept_pages_;
            const auto base_handle = static_cast<std::uint64_t>(page) << page_bits;
            if (unaliased && !retired) {
                const auto survives = [&](std::size_t index, std::uint8_t f) {
                    return (base_handle | index) <= arm_old_frontier
                        ? static_cast<std::uint8_t>((f & ~marked_flag) | old_gen_flag)
                        : static_cast<std::uint8_t>(f & ~(marked_flag | old_gen_flag));
                };
                sweep_page_entries(*stored, 0, freed, survives, [&](std::size_t index, std::uint64_t cells) {
                    dropped(base_handle | index, cells);
                });
            } else {
                for (std::size_t index = 0; index < page_size; ++index) {
                    auto& item = stored->entries[index];
                    if (!item) continue;
                    const auto handle = base_handle | index;
                    if (clear_mark(handle, item)) {
                        if (arm_old_frontier != 0 && handle <= arm_old_frontier) item->flags |= old_gen_flag;
                        else item->flags &= static_cast<std::uint8_t>(~old_gen_flag);
                        continue;
                    }
                    dropped(handle, cells_released_by(handle, Ref{item}));
                    if (track_gc_writes_) stored->forget(item);
                    const bool detachable=!immutable_only ||
                        (item->kind==EntryKind::Text || item->kind==EntryKind::Bytes);
                    stored->leave(item);
                    drop_handle(handle,std::exchange(item,nullptr),detachable ? retired : nullptr);
                }
            }
            if (stored->live() == 0 && page < seal_page) {
                recycle_page(std::exchange(stored, nullptr));
                dead_flat.note(page);
                continue;
            }
            live_pages_[kept++] = page;
        }
        dead_flat.flush();
        freed.flush();
        live_pages_.resize(kept);
        released_pages_ = 0;
    }

    // Whether a page can account for the entry without reading it: its block
    // is of a size class, and nothing else belongs to it (a list aside).
    static bool regular(const Entry* item) noexcept {
        if ((item->flags & (adopted_wide_flag | published_storage_flag)) != 0) return false;
        const auto count = static_cast<std::size_t>(item->count);
        switch (item->kind) {
        case EntryKind::Object: return count < Blocks::largest / 8 && object_bytes(count) <= Blocks::largest;
        case EntryKind::List: return true;
        default: break;
        }
        return (item->flags & inline_flag) != 0 &&
               count <= (Blocks::largest - sizeof(ArrayEntry)) / static_cast<std::size_t>(item->widths.storage);
    }

    // Ends a collection for one page, reading each entry from `begin` on:
    // gives a marked one the flags survives(index, flags), and frees any
    // other after dropped(index, cells). Returns the cells of the freed.
    template <typename Freed, typename Survives, typename Dropped>
    std::uint64_t sweep_page_entries(Page& page, std::size_t begin, Freed& freed, const Survives& survives,
                                     const Dropped& dropped) {
        std::uint64_t cells = 0;
        auto* const entries = page.entries;
        for (std::size_t index = begin; index < page_size; ++index) {
            if ((index & 7U) == 0 && empty_group(entries + index)) {
                index += 7;
                continue;
            }
            // The entries are scattered, and reading each one's flags is
            // most of a sweep: start reading one a few slots ahead.
            if (index + sweep_prefetch < page_size) __builtin_prefetch(entries[index + sweep_prefetch], 1);
            auto* item = entries[index];
            if (!item) continue;
            const auto f = item->flags;
            if ((f & marked_flag) != 0) {
                item->flags = survives(index, f);
                continue;
            }
            const auto held = 1 + item->count;
            dropped(index, held);
            cells += held;
            if (track_gc_writes_) page.forget(item);
            page.leave(item);
            entries[index] = nullptr;
            dispose(item, [&](void* block, std::size_t bytes) { freed.add(block, bytes); });
        }
        return cells;
    }

    // How many dead entries sweep_page_unread() frees at once where they lie
    // one after another.
    static constexpr std::size_t dead_row = 8;
#ifndef NEURA_WASM_RUNTIME
    template <typename Visit>
    static void for_each_mark(const Page& page, const Visit& visit) {
        for (std::size_t w = 0; w < page.marks.size(); ++w) {
            for (auto mask = page.marks[w]; mask != 0; mask &= mask - 1) {
                const auto index = 64 * w + static_cast<std::size_t>(std::countr_zero(mask));
                visit(index, page.entries[index]);
            }
        }
    }

    // Frees the entries of a page from slot `begin` on that have no mark
    // there, clears the marks and returns the cells freed. This one reads
    // each dead entry.
    template <typename Freed>
    std::uint64_t sweep_page_read(Page& page, std::size_t begin, Freed& freed) {
        std::uint64_t cells = 0;
        for (std::size_t index = begin; index < page_size; ++index) {
            auto*& item = page.entries[index];
            if (!item || ((page.marks[index / 64] >> (index % 64)) & 1U) != 0) continue;
            cells += 1 + item->count;
            if (track_gc_writes_) page.forget(item);
            page.leave(item);
            dispose(std::exchange(item, nullptr), [&](void* block, std::size_t bytes) { freed.add(block, bytes); });
        }
        page.marks.fill(0);
        page.marked = 0;
        return cells;
    }

    static constexpr std::uint64_t dead_row_mask = (std::uint64_t{1} << dead_row) - 1;

    // This one reads the dead lists alone, on a page where every other
    // entry owns one block of a size class: the block's address says which,
    // and the page's counts what the dead ones hold.
    template <typename Freed>
    std::uint64_t sweep_page_unread(Page& page, Freed& freed) {
        const auto marked = std::exchange(page.marked, 0);
        if (marked == page.counts) {
            page.marks.fill(0);
            return 0;
        }
        if (track_gc_writes_) {
            page.charge = 0;
            for_each_mark(page, [&](std::size_t, const Entry* item) { page.charge += Page::contribution(item); });
        }
        auto cells = (page.counts - marked) >> 16;
        page.counts = marked;
        for (std::size_t w = 0; w < page.marks.size(); ++w) {
            const auto mask = std::exchange(page.marks[w], 0);
            auto* const group = page.entries + 64 * w;
            // Where to look for a row again after one that was not.
            std::size_t next_row = 0;
            for (std::size_t index = 0; index < 64; ++index) {
                // Entries made one after another lie one after another: a
                // row of dead ones that goes on from the last block freed
                // needs its addresses compared and its slots cleared.
                while (index >= next_row && index + dead_row <= 64) {
                    if (((mask >> index) & dead_row_mask) != 0 || !freed.add_row(group + index)) {
                        next_row = index + dead_row;
                        break;
                    }
                    std::memset(group + index, 0, dead_row * sizeof(*group));
                    index += dead_row;
                }
                if (index == 64) break;
                auto* item = group[index];
                if (!item || ((mask >> index) & 1U) != 0) continue;
                group[index] = nullptr;
                if (freed.add_entry(item)) continue;
                cells += 1 + item->count;
                dispose(item, [&](void* block, std::size_t bytes) { freed.add(block, bytes); });
            }
        }
        return cells;
    }
#endif

public:
    // The pages the last sweep() visited: those that existed. For tests of
    // the cost of a collection; it decides nothing.
    std::size_t last_sweep_pages() const { return swept_pages_; }

    // --- Comparison -----------------------------------------------------

    // Whether two entries, possibly of two heaps, hold the same thing: kind,
    // type, every field and its initialized flag (a field's bits only when
    // it is initialized), every element, every byte, the list version, and
    // the identity number. Marks, declared widths, and storage widths are
    // not compared.
    static bool same(const Heap& a, Ref x, const Heap& b, Ref y) {
        static_cast<void>(a);
        static_cast<void>(b);
        const auto& p = *x.entry_;
        const auto& q = *y.entry_;
        if (p.kind != q.kind || p.type != q.type || p.count != q.count) return false;
        const auto count = static_cast<std::size_t>(p.count);
        switch (p.kind) {
        case EntryKind::Object: {
            const auto& o = object(x);
            const auto& r = object(y);
            if (o.identity != r.identity || p.initialized != q.initialized) return false;
            const auto* of = flag_words(o);
            const auto* rf = flag_words(r);
            if (std::memcmp(of, rf, initialized_words(count) * 8) != 0) return false;
            const auto* ov = field_words(o);
            const auto* rv = field_words(r);
            for (std::size_t i = 0; i < count; ++i) {
                if (field_initialized(o, i) && ov[i] != rv[i]) return false;
            }
            return true;
        }
        case EntryKind::List:
            if (list(x).version != list(y).version) return false;
            [[fallthrough]];
        case EntryKind::Array: {
            const auto& o = sequence(x);
            const auto& r = sequence(y);
            if (o.head.widths.storage == r.head.widths.storage) {
                return count == 0 || std::memcmp(o.data, r.data, count * static_cast<std::size_t>(o.head.widths.storage)) == 0;
            }
            for (std::size_t i = 0; i < count; ++i) {
                if (load(o.data + i * static_cast<std::size_t>(o.head.widths.storage), o.head.widths.storage) !=
                    load(r.data + i * static_cast<std::size_t>(r.head.widths.storage), r.head.widths.storage)) {
                    return false;
                }
            }
            return true;
        }
        case EntryKind::Text:
        case EntryKind::Bytes:
            return count == 0 || std::memcmp(sequence(x).data, sequence(y).data, count) == 0;
        }
        return false;
    }

    // --- Checks ---------------------------------------------------------

    // Empty when the heap's own words agree with each other; else the first
    // disagreement. The handle table record names the page list; every page
    // counts its entries; the existing pages are in live_pages_; no handle
    // above last_handle() has an entry; every entry's header is well formed;
    // every pointer storage group is consistent; and each size class's free
    // blocks and bump range lie in chunks of that class, apart from every
    // live entry's block. For NEURA_TIER3_VERIFY=1 (after native code
    // allocates) and tests; it decides nothing.
    std::string check() const {
        const auto last = blocks_.native.last;
        const auto expected_flat_limit =
            flat_ ? std::min<std::uint64_t>(static_cast<std::uint64_t>(pages_.size()) << page_bits, flat_capacity_) : 0;
        if (handle_table_.pages != pages_.data() || handle_table_.count != pages_.size() ||
            handle_table_.flat != flat_ || handle_table_.flat_limit != expected_flat_limit) {
            return "the handle table record";
        }
        // Free blocks must belong to the pool. Index only its chunks,
        // with one bit per possible block start. This avoids sorting every
        // live handle after every verified allocation or append.
        std::vector<unsigned char*> chunks;
        if (Blocks::pooled) {
            chunks = blocks_.chunks_;
            std::sort(chunks.begin(), chunks.end(), std::less<>());
        }
        std::vector<std::bitset<Blocks::chunk_bytes / 8>> live(chunks.size());
        const auto locate = [&](const void* block) {
            auto it = std::upper_bound(chunks.begin(), chunks.end(), block, std::less<>());
            if (it == chunks.begin()) return chunks.size();
            --it;
            if (!std::less<>()(block, *it + Blocks::chunk_bytes)) return chunks.size();
            return static_cast<std::size_t>(it - chunks.begin());
        };
        for (std::size_t page = 0; page < pages_.size(); ++page) {
            const auto* stored = pages_[page];
            if (!stored) continue;
            if (!std::binary_search(live_pages_.begin(), live_pages_.end(), page)) {
                return "page " + std::to_string(page) + " is not in the page list";
            }
            std::uint64_t counts = 0;
#ifndef NEURA_WASM_RUNTIME
            std::uint64_t charge = 0;
#endif
            for (std::size_t index = 0; index < page_size; ++index) {
                const auto* item = stored->entries[index];
                const auto handle = (std::uint64_t{page} << page_bits) | index;
                if (flat_ && handle < handle_table_.flat_limit && flat_[handle] != item) {
                    return "the flat handle table of handle " + std::to_string(handle);
                }
                if (!item) continue;
                counts += Page::count_of(item);
                if (handle == 0 || handle > last) return "handle " + std::to_string(handle) + " above the last";
                const bool widths = item->kind == EntryKind::Object ||
                    ((item->widths.declared == ElementWidth::W1 || item->widths.declared == ElementWidth::W2 ||
                      item->widths.declared == ElementWidth::W4 || item->widths.declared == ElementWidth::W8) &&
                     (item->widths.storage == item->widths.declared || item->widths.storage == ElementWidth::W8));
                if (static_cast<unsigned>(item->kind) > static_cast<unsigned>(EntryKind::Bytes) || !widths ||
                    (item->flags & ~(marked_flag | inline_flag | region_flag | adopted_wide_flag |
                                     published_storage_flag | gc_dirty_flag | old_gen_flag | gc_scanned_flag)) != 0 ||
                    ((item->flags & (marked_flag | gc_scanned_flag)) != 0 && !keeps_marks_) ||
                    ((item->flags & gc_scanned_flag) != 0 && (item->flags & marked_flag) == 0)) {
                    return "the header of handle " + std::to_string(handle);
                }
                if (item->kind == EntryKind::Object) {
                    // Only a stray write sets a flag that belongs to no field.
                    // It can only be in the last of the flags: those of
                    // the header, or the last word after it.
                    const auto fields = static_cast<std::size_t>(item->count);
                    const auto words = initialized_words(fields);
                    const auto& object = *reinterpret_cast<const ObjectEntry*>(item);
                    const auto flags = words == 0 ? FieldFlags(object).header() : flag_words(object)[words - 1];
                    const auto used = words == 0 ? fields : fields - header_bits - 64 * (words - 1);
                    if (used < 64 && (flags >> used) != 0)
                        return "an initialized field past the last of handle " + std::to_string(handle);
                }
                if ((item->flags & adopted_wide_flag) != 0 &&
                    (item->kind != EntryKind::Array || (item->flags & inline_flag) != 0 ||
                     item->widths.declared != ElementWidth::W8 || item->widths.storage != ElementWidth::W8 ||
                     item->count == 0 || item->count > FinalizedWideArray::max_cells ||
                     !reinterpret_cast<const ArrayEntry*>(item)->data)) {
                    return "the adopted wide payload of handle " + std::to_string(handle);
                }
                if (!chunks.empty()) {
                    const auto chunk = locate(item);
                    if (chunk < chunks.size()) {
                        const auto offset = reinterpret_cast<const unsigned char*>(item) - chunks[chunk];
                        if ((Blocks::chunk_class(item) == Blocks::list_class) != (item->kind == EntryKind::List))
                            return "the size class of handle " + std::to_string(handle);
                        live[chunk].set(static_cast<std::size_t>(offset) / 8);
                    }
                }
#ifndef NEURA_WASM_RUNTIME
                if (track_gc_writes_) charge += Page::contribution(item);
#endif
            }
            if (counts != stored->counts) return "the live count of page " + std::to_string(page);
#ifndef NEURA_WASM_RUNTIME
            for (auto word : stored->marks) {
                if (word) return "uncleared mark bitmap on page " + std::to_string(page);
            }
            if (stored->marked != 0) return "uncleared mark counts on page " + std::to_string(page);
            if (charge != stored->charge) return "incorrect page charge on page " + std::to_string(page);
#endif
        }
        // Pointer storage: every handle of a group is live, names the same
        // entry, and carries no mark outside a collection; a group of one is
        // a storage handle whose original is gone.
        std::size_t grouped = 0;
        for (const auto& [group, members] : storage_groups_) {
            const auto text = "the storage group of handle " + std::to_string(group);
            if (members.empty() || (members.size() == 1 && !is_storage_handle(members.front()))) return text;
            const Entry* shared = nullptr;
            for (std::size_t i = 0; i < members.size(); ++i) {
                const auto member = members[i];
                const auto alias = storage_aliases_.find(member);
                const auto* item = find(member).entry_;
                if (alias == storage_aliases_.end() || alias->second.group != group || alias->second.marked ||
                    item == nullptr || (item->flags & published_storage_flag) == 0 || (shared && item != shared) || (i > 0 && member <= members[i - 1]))
                    return text;
                shared = item;
            }
            grouped += members.size();
        }
        if (grouped != storage_aliases_.size()) return "a storage alias outside its group";
        if (Blocks::pooled) {
            // Null when [start, end) is whole blocks of class c in one
            // chunk, none of them a live entry or free twice.
            const auto free_blocks = [&](const unsigned char* start, const unsigned char* end,
                                         std::size_t c) -> const char* {
                constexpr auto misplaced = " is not whole blocks of a chunk of it";
                if (!std::less<>()(start, end)) return misplaced;
                const auto size = Blocks::sizes[c];
                const auto chunk = locate(start);
                if (chunk == chunks.size() || locate(end - 1) != chunk || Blocks::chunk_class(start) != c) return misplaced;
                const auto from = static_cast<std::size_t>(start - chunks[chunk]);
                const auto to = static_cast<std::size_t>(end - chunks[chunk]);
                if (from < Blocks::chunk_header || (from - Blocks::chunk_header) % size != 0 || (to - from) % size != 0)
                    return misplaced;
                for (auto at = from; at < to; at += size) {
                    if (live[chunk].test(at / 8)) return " holds a live entry or a block twice";
                    live[chunk].set(at / 8);
                }
                return nullptr;
            };
            for (std::size_t c = 0; c < allocator_class_count; ++c) {
                const auto* next = blocks_.native.next[c];
                const auto* end = blocks_.native.end[c];
                if (next != end) {
                    if (const auto* wrong = free_blocks(next, end, c)) return "the bump range of class " + std::to_string(c) + wrong;
                }
                // A run that is listed twice, as in a cycle, has blocks
                // that are free twice.
                for (const void* run = blocks_.native.free[c]; run; run = Blocks::free_successor(run)) {
                    const auto* start = Blocks::run_start(run);
                    const auto* wrong = locate(start) == chunks.size() ? " names a run outside the pool"
                                                                       : free_blocks(start, Blocks::run_end(run, c), c);
                    if (wrong) return "the free list of class " + std::to_string(c) + wrong;
                }
            }
        }
        return {};
    }

    // The heap's words with every block address given as its place among the
    // allocator's chunks (chunk number and offset; a block from operator new
    // as one marker), so that two heaps that made the same allocations and
    // frees compare equal word for word: the last handle and identity, every
    // page and its live count, every live entry's handle, place and words
    // (header, identity and flags and fields, or elements, capacity and
    // version, and the place of a separate buffer), the page list, the
    // pointer storage groups, and each size class's free list and bump
    // range. For tests.
    std::vector<std::uint64_t> snapshot() const {
        std::vector<std::uint64_t> out;
        const auto place = [&](const void* address) -> std::uint64_t {
            if (address == nullptr) return 0;
            if (address == static_cast<const void*>(Blocks::empty_)) return 1;
            const auto chunk = chunk_holding(blocks_.chunks_, address);
            if (chunk < 0) return 2;
            return (std::uint64_t{static_cast<std::size_t>(chunk) + 1} << 32) |
                   static_cast<std::uint64_t>(static_cast<const unsigned char*>(address) - blocks_.chunks_[static_cast<std::size_t>(chunk)]);
        };
        // The two ends of a bump range or a free run, as places in the
        // chunk that holds its blocks: a chunk's header precedes them, so
        // the byte before the end is in it even when the range is empty.
        const auto place_range = [&](const unsigned char* next, const unsigned char* end, std::uint64_t& at_next,
                                     std::uint64_t& at_end) {
            at_next = at_end = 0;
            if (end == nullptr) return;
            const auto chunk = chunk_holding(blocks_.chunks_, end - 1);
            if (chunk < 0) {
                at_next = at_end = 2;
                return;
            }
            const auto base = std::uint64_t{static_cast<std::size_t>(chunk) + 1} << 32;
            const auto* start = blocks_.chunks_[static_cast<std::size_t>(chunk)];
            at_next = base | static_cast<std::uint64_t>(next - start);
            at_end = base | static_cast<std::uint64_t>(end - start);
        };
        out.push_back(blocks_.native.last);
        out.push_back(last_identity_);
        out.push_back(pages_.size());
        for (std::size_t page = 0; page < pages_.size(); ++page) {
            const auto* stored = pages_[page];
            out.push_back(stored ? 1 + stored->counts : 0);
            if (!stored) continue;
            for (std::size_t index = 0; index < page_size; ++index) {
                const auto* item = stored->entries[index];
                if (!item) continue;
                out.push_back((std::uint64_t{page} << page_bits) | index);
                out.push_back(place(item));
                std::uint64_t head[2];
                std::memcpy(head, item, sizeof head);
                head[0] &= ~(std::uint64_t{old_gen_flag} << 8);
                out.insert(out.end(), head, head + 2);
                const auto count = static_cast<std::size_t>(item->count);
                if (item->kind == EntryKind::Object) {
                    const auto* words = reinterpret_cast<const std::uint64_t*>(reinterpret_cast<const ObjectEntry*>(item) + 1);
                    out.push_back(reinterpret_cast<const ObjectEntry*>(item)->identity);
                    out.insert(out.end(), words, words + initialized_words(count) + count);
                    continue;
                }
                const auto& sequence = *reinterpret_cast<const ArrayEntry*>(item);
                out.push_back((item->flags & inline_flag) != 0 ? 0 : place(sequence.data));
                const auto stored_bytes = count * static_cast<std::size_t>(item->widths.storage);
                for (std::size_t i = 0; i < stored_bytes; ++i) out.push_back(sequence.data[i]);
                if (item->kind == EntryKind::List) {
                    const auto& l = *reinterpret_cast<const ListEntry*>(item);
                    out.push_back(l.capacity);
                    out.push_back(l.version);
                }
            }
        }
        out.push_back(live_pages_.size());
        out.insert(out.end(), live_pages_.begin(), live_pages_.end());
        out.push_back(released_pages_);
        // Pointer storage groups, in group order, each with its handles and
        // their storage flags.
        out.push_back(storage_groups_.size());
        for (const auto& [group, members] : storage_groups_) {
            out.push_back(group);
            out.push_back(members.size());
            for (const auto member : members) {
                out.push_back(member);
                out.push_back(is_storage_handle(member) ? 1 : 0);
            }
        }
        for (std::size_t c = 0; c < allocator_class_count; ++c) {
            std::uint64_t at_next = 0, at_end = 0;
            place_range(blocks_.native.next[c], blocks_.native.end[c], at_next, at_end);
            out.push_back(at_next);
            out.push_back(at_end);
            std::size_t steps = 0;
            for (const void* run = blocks_.native.free[c]; run && steps < (std::size_t{1} << 24); ++steps) {
                place_range(Blocks::run_start(run), Blocks::run_end(run, c), at_next, at_end);
                out.push_back(at_next);
                out.push_back(at_end);
                run = Blocks::free_successor(run);
            }
            out.push_back(0);
        }
        out.push_back(blocks_.chunks_.size());
        return out;
    }

    // --- Published layout -----------------------------------------------
    //
    // How an entry is stored, for native code that reads and writes fields
    // and elements inline. A Ref, and the handle table's slot for a live
    // handle, hold the address of the entry's header; the address does not
    // change while the entry is live. Every entry is one block that starts
    // with a 16-byte header (offsets in bytes, host byte order):
    //
    //   0   kind            uint8   EntryKind
    //   1   flags           uint8   bit 0 marked, bit 1 data is inline,
    //                               bit 2 region, bit 3 adopted W8 payload,
    //                               bit 4 published through retained storage,
    //                               bit 5 copied GC row invalidated
    //   2   initialized     two bytes of field flags on objects
    //                       Sequences use those same bytes as follows.
    //   2   declared width  uint8   ElementWidth passed (W1 for text and bytes)
    //   3   storage width   uint8   ElementWidth the elements are stored at
    //                               now: the declared width, or W8 once a
    //                               value did not fit
    //   4   type            uint32  layout of an object, type index otherwise
    //   8   count           uint64  fields of an object, elements of an array
    //                               or list, bytes of text or bytes
    //
    // Object: 16 identity (uint64, zero while not requested). The flags
    //   for the first 16 fields occupy the two width bytes. From 24, any
    //   remaining flags, padded to a whole number of words. Field i uses
    //   bit i % 8 of field_flag_offset(i). Fields follow as uint64 words
    //   at first_field_offset(count). An object never widens.
    // Array, text, bytes: 16 data (a pointer to element 0); 24 the inline
    //   elements, count of them at the storage width. Text and bytes are
    //   always inline at W1. An array whose storage widened has flag bit 1
    //   clear and data pointing to a separate buffer of count uint64 words.
    //   An adopted W8 array has the same pointer-based access layout, with
    //   a standalone ArrayEntry and an external payload released by delete[].
    // List: 16 data (a pointer to a separate buffer; while the capacity is
    //   zero, to a static block that holds nothing), 24 capacity (uint64, elements the buffer holds at the storage
    //   width), 32 version (uint64). Flag bit 1 is always clear. The buffer
    //   moves when the list grows or widens; the header does not.
    //
    // A reader takes the width from byte 3 and the elements from the pointer
    // at 16, for any array, list, text, or bytes entry. An element narrower
    // than eight bytes holds the low bytes of its bits; the bits above the
    // storage width are zero. A writer that stores a value with a bit above
    // the storage width must widen the collection first, as set_element()
    // does; native code calls back into the heap for that.
    static constexpr std::size_t kind_offset() { return offsetof(Entry, kind); }
    static constexpr std::size_t flags_offset() { return offsetof(Entry, flags); }
    static constexpr std::size_t declared_width_offset() { return offsetof(Entry, widths.declared); }
    static constexpr std::size_t storage_width_offset() { return offsetof(Entry, widths.storage); }
    static constexpr std::size_t type_offset() { return offsetof(Entry, type); }
    static constexpr std::size_t count_offset() { return offsetof(Entry, count); }
    static constexpr std::uint8_t marked_flag_mask() { return marked_flag; }
    static constexpr std::uint8_t inline_flag_mask() { return inline_flag; }
    static constexpr std::size_t identity_offset() { return offsetof(ObjectEntry, identity); }
    static constexpr unsigned header_bits = 16;
    static constexpr std::size_t header_flags_offset() { return offsetof(Entry, initialized); }
    static constexpr std::size_t initialized_offset() { return sizeof(ObjectEntry); }
    static constexpr std::size_t field_flag_offset(std::size_t field) {
        return field < header_bits ? header_flags_offset() + field / 8
                                   : initialized_offset() + (field - header_bits) / 8;
    }
    static constexpr unsigned char field_flag_mask(std::size_t field) {
        return static_cast<unsigned char>(1U << (field % 8));
    }
    // Count only whole words after the identity. The first 16 flags fit in the header.
    static constexpr std::size_t initialized_words(std::size_t fields) {
        return fields / 64 + (fields % 64 > header_bits);
    }
    static constexpr std::size_t first_field_offset(std::size_t fields) {
        return sizeof(ObjectEntry) + 8 * initialized_words(fields);
    }
    static constexpr std::size_t length_offset() { return offsetof(Entry, count); }
    static constexpr std::size_t data_offset() { return offsetof(ArrayEntry, data); }
    static constexpr std::size_t inline_data_offset() { return sizeof(ArrayEntry); }
    static constexpr std::size_t list_capacity_offset() { return offsetof(ListEntry, capacity); }
    // Gives the full list `entry` (a ListEntry) room for another element, as
    // append does; for native code, which grows a list without leaving.
    void grow_list_entry(void* entry) { grow(*static_cast<ListEntry*>(entry)); }
    // As grow_list_entry, when the pool has a block of the doubled size at
    // hand. Otherwise false, and nothing has changed. Neither a chunk nor
    // malloc is asked, so nothing here can fail.
    bool try_grow_list_entry(void* entry) noexcept {
        auto& item = *static_cast<ListEntry*>(entry);
        const auto w = static_cast<std::size_t>(item.array.head.widths.storage);
        const auto capacity = static_cast<std::size_t>(item.capacity);
        if (capacity > Blocks::largest / 2) return false;
        const auto bytes = std::max(2 * capacity, initial_list_capacity(w)) * w;
        if (bytes > Blocks::largest) return false;
        const auto c = Blocks::class_of(bytes);
        auto* data = static_cast<unsigned char*>(blocks_.try_allocate_in(c));
        if (data == nullptr) return false;
        const auto room = static_cast<std::size_t>(Blocks::sizes[c]) / w;
        const auto length = static_cast<std::size_t>(item.array.head.count);
        note_gc_write(Ref{&item.array.head});
        annotate_list(item.array.data, capacity, w, length, capacity);
        if (length != 0) std::memcpy(data, item.array.data, length * w);
        blocks_.deallocate(item.array.data, capacity * w);
        item.array.data = data;
        item.capacity = room;
        annotate_list(item, room, length);
        return true;
    }
    // Gives the byte list `entry` room for `bytes` more, as the first `singles`
    // of them appended one at a time and the rest by one append_byte_run do.
    void grow_list_entry_for_run(void* entry, std::size_t bytes, std::size_t singles) {
        auto& item = *static_cast<ListEntry*>(entry);
        const auto length = static_cast<std::size_t>(item.array.head.count);
        while (item.capacity < length + singles) grow(item, static_cast<std::size_t>(item.capacity) + 1);
        if (item.capacity < length + bytes) grow(item, length + bytes);
    }
    static constexpr std::size_t list_version_offset() { return offsetof(ListEntry, version); }

    // The handle table. A live handle h names the entry whose header address
    // is word (h & handle_page_mask()) of its page's slots, which the pointer
    // at page_entries_offset() of the page names; the page is word
    // (h >> handle_page_bits()) of `pages` when that is below `count` and not
    // null. Below `flat_limit` the slot is also word h of `flat`: there the
    // pages' slots are stretches of the flat table, and one store fills
    // both. At page_counts_offset() a page
    // counts its entries (uint64, page_count()). A slot holds null for a
    // handle not assigned
    // yet or freed. The record lives as long as the heap; the heap rewrites
    // it whenever its page list is resized, and the page words themselves
    // are the heap's own.
    struct HandleTable {
        Page* const* pages;
        std::uint64_t count;
        Entry* const* flat;
        std::uint64_t flat_limit;
    };
    // The mapping is initially zero, and every freed slot is cleared. Only
    // extend_flat_table() moves it.
    std::uint64_t mapped_handles() const noexcept { return flat_ ? flat_capacity_ : 0; }
    // For the owner at a collection: a heap whose handles have passed the end
    // of its flat table gets one of extended_flat_capacity handles. True when
    // the table moved, so that whoever keeps its address reads it again. No
    // other thread reads the table: what a helper marks or releases is handed
    // to it as copies. Without that many free addresses the heap keeps the
    // table it has, and the handles past it are looked up through the pages.
    bool extend_flat_table() noexcept {
#ifdef NEURA_HEAP_FLAT_TABLE
        if (blocks_.native.last < flat_capacity_ || !flat_ || flat_capacity_ != flat_capacity || flat_kept_) [[likely]]
            return false;
        flat_kept_ = true;
        return move_flat_table();
#else
        return false;
#endif
    }
    // Small interpreter-only heaps use the first page directly. A native
    // chain can benefit from a flat lookup even on a single hot object.
    void prepare_native_handles() noexcept { ensure_flat(); }
    const HandleTable* handle_table() const { return &handle_table_; }
    static constexpr unsigned handle_page_bits() { return page_bits; }
    static constexpr std::uint64_t handle_page_mask() { return page_mask; }
    static constexpr std::size_t page_entries_offset() { return offsetof(Page, entries); }
    static constexpr std::size_t page_counts_offset() { return offsetof(Page, counts); }
    // What one more entry adds to that word: a handle in use, and the cells
    // of an entry that is not a list.
    static constexpr unsigned page_cells_shift() { return 16; }
    static constexpr std::uint64_t page_count(std::uint64_t cells) { return 1 + (cells << 16); }
#ifndef NEURA_WASM_RUNTIME
    static constexpr std::size_t page_charge_offset() { return offsetof(Page, charge); }
    // One immediate add for a native object. A page holds at most 256
    // handles, each contributing at most 4095 cells to this summary.
    static constexpr std::uint64_t page_charge(std::uint64_t cells) { return (1u << 20) + cells; }
#endif

    // Where an address lies among chunks of the allocator's chunk size
    // (`chunks` holds their start addresses in the order they were taken),
    // as an index into `chunks`, or -1. The system may place one chunk right
    // after another, so the address one past the end of a chunk belongs to
    // the next: look up a range's last byte rather than its end. Which
    // chunks are adjacent depends on the system's allocator, so nothing that
    // compares two heaps may depend on it.
    static std::ptrdiff_t chunk_holding(const std::vector<unsigned char*>& chunks, const void* address) {
        const auto* byte = static_cast<const unsigned char*>(address);
        for (std::size_t i = 0; i < chunks.size(); ++i) {
            if (std::less_equal<>()(chunks[i], byte) && std::less<>()(byte, chunks[i] + Blocks::chunk_bytes)) {
                return static_cast<std::ptrdiff_t>(i);
            }
        }
        return -1;
    }
    static constexpr std::size_t chunk_size() { return Blocks::chunk_bytes; }

    static constexpr std::size_t chunks_in_group() { return Blocks::group_chunks; }

    // Only the untouched allocation crosses threads. The owner chooses the
    // size class and publishes its bump range at an ordinary refill.
    struct ChunkDelete {
        void operator()(unsigned char* bytes) const noexcept { ::operator delete(bytes, std::align_val_t{chunk_size()}); }
    };
    using ChunkReserve = std::unique_ptr<unsigned char, ChunkDelete>;
    struct AllocationStats {
        std::uint64_t chunk_refills = 0;
        std::uint64_t large_blocks = 0;
        std::uint64_t page_refills = 0;
        std::uint64_t reserve_hits = 0;
    };
    static ChunkReserve make_chunk_reserve() noexcept {
        if (!Blocks::pooled) return {};
        return ChunkReserve{static_cast<unsigned char*>(
            ::operator new(chunk_size(), std::align_val_t{chunk_size()}, std::nothrow))};
    }
    void enable_chunk_reserve() noexcept { blocks_.reserve_enabled_ = true; }
    bool needs_chunk_reserve() const noexcept {
        return Blocks::pooled && blocks_.reserve_enabled_ && !blocks_.reserve_;
    }
    void publish_chunk_reserve(ChunkReserve chunk) noexcept {
        if (needs_chunk_reserve()) blocks_.reserve_ = std::move(chunk);
    }
    const AllocationStats& allocation_stats() const noexcept { return blocks_.stats_; }

    // The block allocator's words (Blocks): for size class c, [next[c],
    // end[c]) is its bump range, whole blocks that the next allocations
    // take in ascending order, and `free[c]` the first of its free runs,
    // which becomes the bump range once that is empty. A run's name is its
    // address, with bit 0 set when it is a single block; its first word is
    // the name of the next run (null for the last), and a longer run's
    // second word its end. `last` is the highest handle assigned
    // (last_handle()). These are the words the heap itself allocates with,
    // not copies: a writer that takes a block or assigns a handle exactly
    // as Blocks::allocate and store_new() do leaves the heap as they
    // would. A request of `bytes` (at most allocator_largest()) takes a
    // block of class allocator_class_of(bytes), allocator_class_size()
    // bytes long; a list's entry takes one of list_entry_class().
    static constexpr std::size_t allocator_class_count = 37;
    struct NativeAllocator {
        std::array<void*, allocator_class_count> free;
        std::array<unsigned char*, allocator_class_count> next;
        std::array<unsigned char*, allocator_class_count> end;
        std::uint64_t last;
    };
    NativeAllocator* native_allocator() { return &blocks_.native; }
    // Whether entries come from the size classes (false under
    // AddressSanitizer, where every block comes from operator new or the
    // pool poisons its free blocks): only then may native code allocate
    // with native_allocator().
    static constexpr bool native_allocation() { return Blocks::native_pool; }
    static constexpr std::size_t allocator_largest() { return Blocks::largest; }
    // How far past a block popped from a free list allocation prefetches:
    // a sweep leaves the list ascending (Blocks::FreeChain), so the blocks
    // the next allocations of the class take lie about this far ahead.
    static constexpr std::int32_t allocator_prefetch_distance() { return Blocks::prefetch_distance; }
    static constexpr std::size_t allocator_class_of(std::size_t bytes) { return Blocks::class_of(bytes); }
    // The size of an empty list's entry, and the buffer it starts with.
    static constexpr std::size_t list_entry_bytes() { return sizeof(ListEntry); }
    static constexpr std::size_t list_entry_class() { return Blocks::list_class; }
    static unsigned char* empty_list_data() noexcept { return Blocks::empty_block(); }
    static constexpr std::size_t allocator_class_size(std::size_t c) { return Blocks::sizes[c]; }
    // The block of an object of `fields` fields.
    static constexpr std::size_t object_block_bytes(std::size_t fields) { return object_bytes(fields); }

private:
    static constexpr std::uint8_t marked_flag = 1;
    static constexpr std::uint8_t inline_flag = 2;
    // NVR 1.7: the entry belongs to a storage region, not to the collector.
    static constexpr std::uint8_t region_flag = 4;
    static constexpr std::uint8_t adopted_wide_flag = 8;
    static constexpr std::uint8_t published_storage_flag = 16;
    static constexpr std::uint8_t gc_dirty_flag = 32;
    static constexpr std::uint8_t old_gen_flag = 64;
    // An incremental mark has visited the entry's edges (the entry is marked
    // too). Cleared with the mark.
    static constexpr std::uint8_t gc_scanned_flag = 128;

    void note_gc_write(Ref ref) noexcept {
        const auto f = ref.entry_->flags;
        if ((f & old_gen_flag) != 0) {
            if (old_writes_.next == old_writes_.end) old_writes_.dirty = 1;
            else {
                *old_writes_.next++ = ref.entry_;
                ref.entry_->flags = static_cast<std::uint8_t>(f & ~old_gen_flag);
                if (track_gc_writes_) ref.entry_->flags |= gc_dirty_flag;
                return;
            }
        }
        if (track_gc_writes_) ref.entry_->flags = static_cast<std::uint8_t>(f | gc_dirty_flag);
    }

    // The header every entry starts with (Published layout).
    struct Entry {
        EntryKind kind;
        std::uint8_t flags;
        // The constructor keeps two widths without their own braces from
        // initializing the header: in an object they would be flags.
        struct Widths {
            constexpr Widths() = default;
            constexpr Widths(ElementWidth d, ElementWidth s) : declared(d), storage(s) {}
            ElementWidth declared;
            ElementWidth storage;
        };
        union {
            Widths widths;
            std::array<unsigned char, header_bits / 8> initialized;
        };
        std::uint32_t type;
        std::uint64_t count;
    };
    // An object's header. Any extra flag words and its fields follow.
    struct ObjectEntry {
        Entry head;
        std::uint64_t identity;
    };
    // The header of an array, text, or bytes entry; inline data follows.
    struct ArrayEntry {
        Entry head;
        alignas(8) unsigned char* data;
    };
    // The header of a list; its elements are in a separate buffer.
    struct ListEntry {
        ArrayEntry array;
        std::uint64_t capacity;
        std::uint64_t version;
    };
    static_assert(std::is_standard_layout_v<Entry> && std::is_standard_layout_v<ObjectEntry> &&
                  std::is_standard_layout_v<ArrayEntry> && std::is_standard_layout_v<ListEntry>);
    static_assert(std::is_trivially_destructible_v<ObjectEntry> && std::is_trivially_destructible_v<ListEntry>);
    static_assert(sizeof(Entry) == 16 && sizeof(ObjectEntry) == 24 && sizeof(ArrayEntry) == 24 &&
                  sizeof(ListEntry) == 40);

    // The entry a Ref names, as the header of its kind.
    static ObjectEntry& object(Ref ref) { return *reinterpret_cast<ObjectEntry*>(ref.entry_); }
    static ArrayEntry& sequence(Ref ref) { return *reinterpret_cast<ArrayEntry*>(ref.entry_); }
    static ListEntry& list(Ref ref) { return *reinterpret_cast<ListEntry*>(ref.entry_); }
    static std::uint64_t* flag_words(ObjectEntry& item) { return reinterpret_cast<std::uint64_t*>(&item + 1); }
    static const std::uint64_t* flag_words(const ObjectEntry& item) {
        return reinterpret_cast<const std::uint64_t*>(&item + 1);
    }
    // Marks every field of a new object initialized: those of the header, then
    // the rest by whole words. The bits past the last field stay 0, which
    // same() relies on.
    static void set_all_field_flags(ObjectEntry& item) {
        const auto fields = static_cast<std::size_t>(item.head.count);
        const auto first = (1U << std::min<std::size_t>(fields, header_bits)) - 1;
        item.head.initialized[0] = static_cast<std::uint8_t>(first);
        item.head.initialized[1] = static_cast<std::uint8_t>(first >> 8);
        if (fields <= header_bits) return;
        const auto left = fields - header_bits;
        auto* flags = flag_words(item);
        std::fill_n(flags, left / 64, ~std::uint64_t{0});
        if (const auto rest = left % 64; rest != 0) flags[left / 64] = (std::uint64_t{1} << rest) - 1;
    }
    template <class Object>
    static auto& flag_byte(Object& item, std::size_t field) {
        if (field < header_bits) return item.head.initialized[field / 8];
        using Byte = std::conditional_t<std::is_const_v<Object>, const unsigned char, unsigned char>;
        return reinterpret_cast<Byte*>(&item + 1)[(field - header_bits) / 8];
    }
    // initialized_words() of an entry there is, whose count is far from the
    // largest: the sum cannot wrap.
    static std::size_t initialized_words_of(const ObjectEntry& item) {
        return (static_cast<std::size_t>(item.head.count) + 63 - header_bits) / 64;
    }
    static bool field_initialized(const ObjectEntry& item, std::size_t field) {
        return (flag_byte(item, field) & field_flag_mask(field)) != 0;
    }
    // The flags of an object for a loop over its fields, which writes none:
    // those of the header are read once.
    class FieldFlags {
    public:
        explicit FieldFlags(const ObjectEntry& item)
            : item_(item), header_(item.head.initialized[0] | std::uint32_t{item.head.initialized[1]} << 8) {
            static_assert(header_bits == 16);
        }
        bool operator[](std::size_t field) const {
            if (field < header_bits) return ((header_ >> field) & 1U) != 0;
            return field_initialized(item_, field);
        }
        // The first header_bits of them.
        std::uint64_t header() const { return header_; }

    private:
        const ObjectEntry& item_;
        std::uint32_t header_;
    };
    static void set_field_flag(ObjectEntry& item, std::size_t field, bool initialized = true) {
        auto& byte = flag_byte(item, field);
        const auto bit = field_flag_mask(field);
        byte = static_cast<unsigned char>(initialized ? byte | bit : byte & ~bit);
    }
    static std::uint64_t* field_words(ObjectEntry& item) {
        return flag_words(item) + initialized_words_of(item);
    }
    static const std::uint64_t* field_words(const ObjectEntry& item) {
        return flag_words(item) + initialized_words_of(item);
    }

    static bool text_like(EntryKind kind) { return kind == EntryKind::Text || kind == EntryKind::Bytes; }

    // Whether `bits` has no bit above `width` bytes.
    NEURA_HEAP_INLINE static bool fits(std::uint64_t bits, ElementWidth width) {
        return width == ElementWidth::W8 || (bits >> (8 * static_cast<unsigned>(width))) == 0;
    }

    NEURA_HEAP_INLINE static void store(std::uint64_t bits, unsigned char* out, ElementWidth width) {
        switch (width) {
        case ElementWidth::W1: { const auto v = static_cast<std::uint8_t>(bits); std::memcpy(out, &v, 1); break; }
        case ElementWidth::W2: { const auto v = static_cast<std::uint16_t>(bits); std::memcpy(out, &v, 2); break; }
        case ElementWidth::W4: { const auto v = static_cast<std::uint32_t>(bits); std::memcpy(out, &v, 4); break; }
        case ElementWidth::W8: std::memcpy(out, &bits, 8); break;
        }
    }

    NEURA_HEAP_INLINE static std::uint64_t load(const unsigned char* in, ElementWidth width) {
        switch (width) {
        case ElementWidth::W1: return *in;
        case ElementWidth::W2: { std::uint16_t v = 0; std::memcpy(&v, in, 2); return v; }
        case ElementWidth::W4: { std::uint32_t v = 0; std::memcpy(&v, in, 4); return v; }
        case ElementWidth::W8: break;
        }
        std::uint64_t v = 0;
        std::memcpy(&v, in, 8);
        return v;
    }

    // Blocks for entries and list buffers. Blocks up to `largest` bytes come
    // from chunks of `chunk_bytes`, each carved, as it is first needed, into
    // blocks of one size class; a freed block goes on its class's free list
    // and is the next one that class hands out. Larger blocks come from
    // malloc and go back to free; one that grows is reallocated, which can
    // move its pages rather than copy them. Chunks come in groups, which
    // are kept until the heap is destroyed: a group is returned to the
    // system (or left to the thread's next heap) only then, when all of its
    // blocks are free, so freeing never walks a chunk and no block of a
    // live entry is ever moved. Under
    // AddressSanitizer every block comes from malloc instead, unless
    // NEURA_HEAP_POOL_UNDER_SANITIZERS is defined; the pool then poisons the
    // blocks it holds.
    class Blocks {
    public:
        Blocks() = default;
        Blocks(const Blocks&) = delete;
        Blocks& operator=(const Blocks&) = delete;
        ~Blocks() {
#if !defined(NEURA_HEAP_ADDRESS_SANITIZER) && !defined(NEURA_WASM_RUNTIME)
            if (pooled) {
                auto* tls = detail::thread_cache<TlsGroupCache>();
#ifdef NEURA_HEAP_FLAT_TABLE
                for (; groups_.size() > small_groups; groups_.pop_back()) util::unmap_huge_page(groups_.back());
#endif
                for (auto* group : groups_) {
                    if (tls && tls->count < tls->groups.size()) tls->groups[tls->count++] = group;
                    else delete_group(group);
                }
                return;
            }
#endif
            for (auto* chunk : chunks_) unpoison(chunk, chunk_used);
            for (auto* group : groups_) delete_group(group);
        }

        // The bytes a block allocated for `bytes` holds.
        static std::size_t usable(std::size_t bytes) {
            if (!pooled || bytes == 0 || bytes > largest) return bytes;
            return sizes[class_of(bytes)];
        }

        // A block of at least `bytes` bytes, aligned to 8. For 0, a static
        // block that holds nothing, so that no element pointer is null.
        void* allocate(std::size_t bytes) {
            if (bytes == 0) return empty_;
            if (unpooled(bytes)) {
                auto* block = detail::allocate_unpooled(bytes);
                note_unpooled(bytes);
                return block;
            }
            return allocate_in(class_of(bytes));
        }

        // Whether a block of `bytes` bytes comes from no size class, so that
        // detail::allocate_unpooled() can make it before the heap takes it.
        static constexpr bool unpooled(std::size_t bytes) { return !pooled || bytes > largest; }
        // Counts such a block, made outside, as allocate() would.
        void note_unpooled(std::size_t bytes) {
#ifndef NEURA_WASM_RUNTIME
            // A list on a regular page can grow an unpooled buffer
            // without changing its entry. It must be freed individually.
            saved_.reset();
#endif
            if (reserve_enabled_ && bytes > largest) ++stats_.large_blocks;
        }

        // The block of a list's entry.
        void* allocate_list_entry() {
            return pooled ? allocate_in(list_class) : allocate(sizeof(ListEntry));
        }

        // A block of size class `c`.
        void* allocate_in(std::size_t c) {
            if (native.next[c] == native.end[c] && !take_run(c)) add_chunk(c);
            return bump(c);
        }

        // A block of at least `new_bytes` bytes holding the first `keep`
        // bytes of `block`, which allocate(`old_bytes`) returned, and which
        // is freed. Two blocks outside the size classes are reallocated: a
        // large one moves by remapping its pages rather than by a copy.
        void* reallocate(void* block, std::size_t old_bytes, std::size_t new_bytes, std::size_t keep) {
            if (old_bytes != 0 && new_bytes != 0 && (!pooled || (old_bytes > largest && new_bytes > largest))) {
                auto* moved = detail::reallocate_unpooled(block, new_bytes);
                if (reserve_enabled_ && new_bytes > largest) ++stats_.large_blocks;
                return moved;
            }
            auto* moved = allocate(new_bytes);
            if (keep != 0) std::memcpy(moved, block, keep);
            deallocate(block, old_bytes);
            return moved;
        }

        // Frees a block that allocate(`bytes`) returned.
        void deallocate(void* block, std::size_t bytes, detail::RetiredBlocks* retired = nullptr) {
            if (bytes == 0) return;
            if (!pooled || bytes > largest) {
                if (!retired || !retired->add(block, bytes)) std::free(block);
                return;
            }
            const auto c = chunk_class(block);
            unpoison(block, sizes[c]);
            std::memcpy(block, &native.free[c], sizeof(void*));
            native.free[c] = as_run(block, true);
            poison(block, sizes[c]);
        }

        // Freed blocks gathered in the order they were freed, then put at
        // the front of their class's free list in that order by flush(),
        // so a sweep in handle order keeps a class's list in ascending
        // allocation order from one collection to the next. A block that
        // starts where the one before it ended joins its run. Only the
        // first two words of a run are written, once it has ended: a sweep
        // that knows its blocks by address alone leaves the dead entries in
        // whatever cache they are.
        class FreeRuns {
        public:
            // Frees an entry's block, whose address is all this reads,
            // unless it is a list's: false then.
            bool add_entry(void* block) noexcept {
                if (block == ends_[last_]) {
                    ends_[last_] += sizes[last_];
                    poison(block, sizes[last_]);
                    return true;
                }
                const auto c = chunk_class(block);
                if (c == list_class) return false;
                last_ = c;
                add_in(block, c);
                return true;
            }
            // Frees the dead_row blocks at `row` if they are the ones that
            // follow the last block freed by add_entry(); frees nothing and
            // returns false otherwise. They are all of its class, and so no
            // list's: a chunk has blocks of one class, and starts with a
            // header, so no row goes on into another chunk.
            template <typename Item>
            bool add_row(Item* const* row) noexcept {
                const auto size = static_cast<std::uintptr_t>(sizes[last_]);
                const auto first = reinterpret_cast<std::uintptr_t>(ends_[last_]);
                if (reinterpret_cast<std::uintptr_t>(row[0]) != first || first == 0) return false;
                std::uintptr_t differ = 0;
                for (std::size_t i = 0; i < dead_row; ++i) differ |= reinterpret_cast<std::uintptr_t>(row[i]) ^ (first + i * size);
                if (differ != 0) return false;
                poison(ends_[last_], dead_row * sizes[last_]);
                ends_[last_] += dead_row * sizes[last_];
                return true;
            }
            // Frees a block of a size class.
            void add(void* block) noexcept { add_in(block, chunk_class(block)); }

            // A single run immediately before its class's bump range can
            // be reused in place. In particular, resetting a short run of
            // a reusable VM then costs no writes to the freed blocks.
            // With `join`, a class whose runs did not end in the order of
            // their places gets them joined and ordered first.
            void flush(NativeAllocator& native, bool may_rewind, bool join) noexcept {
                for (std::size_t c = 0; c < allocator_class_count; ++c) {
                    if (!starts_[c]) continue;
                    if (may_rewind && !heads_[c] && ends_[c] == native.next[c]) {
                        native.next[c] = starts_[c];
                        starts_[c] = ends_[c] = nullptr;
                        continue;
                    }
                    finish(c);
                    if (join && disordered_[c] && count_[c] >= join_runs && bytes_[c] / sizes[c] < join_blocks * count_[c]) {
                        join_runs_of(c);
                    }
                    link(tails_[c], native.free[c]);
                    native.free[c] = std::exchange(heads_[c], nullptr);
                    starts_[c] = ends_[c] = tails_[c] = nullptr;
                    disordered_[c] = false;
                    count_[c] = bytes_[c] = places_[c] = 0;
                }
                last_ = 0;
            }

        private:
            void add_in(void* block, std::size_t c) noexcept {
                auto* start = static_cast<unsigned char*>(block);
                if (start != ends_[c]) {
                    if (starts_[c]) finish(c);
                    starts_[c] = start;
                }
                ends_[c] = start + sizes[c];
                poison(block, sizes[c]);
            }
            // Writes the open run of class c and puts it at the end.
            void finish(std::size_t c) noexcept {
                auto* start = starts_[c];
                const auto at = place(start);
                disordered_[c] |= at < places_[c];
                places_[c] = at;
                ++count_[c];
                bytes_[c] += static_cast<std::size_t>(ends_[c] - start);
                append(c, start, ends_[c]);
            }
            // Writes a run of class c and puts it at the end.
            void append(std::size_t c, unsigned char* start, unsigned char* end) noexcept {
                const bool single = static_cast<std::size_t>(end - start) == sizes[c];
                if (!single) {
                    unpoison(start + sizeof(void*), sizeof(void*));
                    std::memcpy(start + sizeof(void*), &end, sizeof(void*));
                    poison(start + sizeof(void*), sizeof(void*));
                }
                link(start, nullptr);
                if (tails_[c]) link(tails_[c], as_run(start, single));
                else heads_[c] = as_run(start, single);
                tails_[c] = start;
            }

            // A sweep frees in the order of the handles. Where that is not
            // the order of the blocks (a list's buffer is younger than its
            // entry), neighbours end up in runs of their own, and the next
            // sweep finds the blocks in the order these runs were taken:
            // nothing would ever join them again. This puts the runs of a
            // class in order, chunk by chunk, and joins neighbours. It
            // compares no runs with each other and allocates nothing: the
            // runs are first given to their chunks, whose headers hold the
            // lists, in the order the chunks were first met.
            void join_runs_of(std::size_t c) noexcept {
                unsigned char* first = nullptr;
                unsigned char* last = nullptr;
                for (const void* run = std::exchange(heads_[c], nullptr); run;) {
                    const void* next = free_successor(run);
                    auto* chunk = chunk_of(run_start(run));
                    ChunkRuns runs;
                    std::memcpy(&runs, chunk + chunk_runs, sizeof runs);
                    if (!runs.head) {
                        if (last) set_next(last, chunk);
                        else first = chunk;
                        last = chunk;
                        runs.next = nullptr;
                    }
                    link(run_start(run), const_cast<void*>(runs.head));
                    runs.head = run;
                    std::memcpy(chunk + chunk_runs, &runs, sizeof runs);
                    run = next;
                }
                tails_[c] = nullptr;
                // One bit per possible start or end of a run. An end that is
                // another run's start flips the same bit twice.
                std::array<std::uint64_t, chunk_bytes / 512 + 1> ends{};
                for (auto* chunk = first; chunk;) {
                    ChunkRuns runs;
                    std::memcpy(&runs, chunk + chunk_runs, sizeof runs);
                    for (const void* run = runs.head; run; run = free_successor(run)) {
                        const auto flip = [&](const unsigned char* at) {
                            const auto bit = static_cast<std::size_t>(at - chunk) / 8;
                            ends[bit / 64] ^= std::uint64_t{1} << (bit % 64);
                        };
                        flip(run_start(run));
                        flip(run_end(run, c));
                    }
                    unsigned char* start = nullptr;
                    for (std::size_t w = 0; w < ends.size(); ++w) {
                        for (auto bits = std::exchange(ends[w], 0); bits != 0; bits &= bits - 1) {
                            auto* at = chunk + 8 * (64 * w + static_cast<std::size_t>(std::countr_zero(bits)));
                            if (start) append(c, std::exchange(start, nullptr), at);
                            else start = at;
                        }
                    }
                    const ChunkRuns none{};
                    std::memcpy(chunk + chunk_runs, &none, sizeof none);
                    chunk = runs.next;
                }
            }
            static void set_next(unsigned char* chunk, unsigned char* next) noexcept {
                std::memcpy(chunk + chunk_runs + offsetof(ChunkRuns, next), &next, sizeof next);
            }
            // Where a block lies: the number of its chunk, then its offset.
            static std::uint64_t place(const unsigned char* block) noexcept {
                const auto* chunk = chunk_of(block);
                std::uint32_t number = 0;
                std::memcpy(&number, chunk + chunk_number, sizeof number);
                return std::uint64_t{number} << 32 | static_cast<std::uint64_t>(block - chunk);
            }
            static void link(unsigned char* run, void* following) noexcept {
                unpoison(run, sizeof(void*));
                std::memcpy(run, &following, sizeof(void*));
                poison(run, sizeof(void*));
            }

            std::array<unsigned char*, allocator_class_count> starts_{}, ends_{}, tails_{};
            std::array<void*, allocator_class_count> heads_{};
            std::size_t last_ = 0;
            // Of the runs written since the last flush: how many, their
            // bytes, the place of the last one, and whether one lies before
            // the one written ahead of it.
            std::array<std::size_t, allocator_class_count> count_{}, bytes_{};
            std::array<std::uint64_t, allocator_class_count> places_{};
            std::array<bool, allocator_class_count> disordered_{};
        };

        // The runs one sweep frees, for the lists of `blocks`.
        class FreeChain {
        public:
            explicit FreeChain(Blocks& blocks) noexcept : blocks_(blocks) {}
            FreeChain(const FreeChain&) = delete;
            FreeChain& operator=(const FreeChain&) = delete;
            ~FreeChain() { flush(); }

            bool add_entry(void* block) noexcept { return runs_.add_entry(block); }
            template <typename Item>
            bool add_row(Item* const* row) noexcept { return runs_.add_row(row); }
            void add(void* block, std::size_t bytes) {
                if (bytes == 0) return;
                if (!pooled || bytes > largest) blocks_.deallocate(block, bytes);
                else runs_.add(block);
            }
            void flush() noexcept { runs_.flush(blocks_.native, true, true); }

        private:
            Blocks& blocks_;
            FreeRuns runs_;
        };

        // Can the second request succeed if the first one does? In a
        // shared class the two blocks may come from two runs.
        bool can_allocate_fast_after(std::size_t first, std::size_t second) const noexcept {
            if (!native_pool || first > largest || !second || second > largest) return false;
            const auto c = class_of(second);
            const std::size_t wanted = c == class_of(first) ? 2 : 1;
            auto found = static_cast<std::size_t>(native.end[c] - native.next[c]) / sizes[c];
            for (const auto* run = native.free[c]; run && found < wanted; run = free_successor(run))
                found += static_cast<std::size_t>(run_end(run, c) - run_start(run)) / sizes[c];
            return found >= wanted;
        }

        // Whether try_allocate_in(c) gives a block.
        bool can_allocate_in(std::size_t c) const noexcept {
            return native_pool && (native.next[c] != native.end[c] || native.free[c] != nullptr);
        }

        // Whether allocate(`bytes`) has a free block of the class at hand.
        bool can_allocate_fast(std::size_t bytes) const noexcept {
            return bytes != 0 && bytes <= largest && can_allocate_in(class_of(bytes));
        }

        void* try_allocate_fast(std::size_t bytes) noexcept {
            if (!native_pool || bytes == 0 || bytes > largest) return nullptr;
            return try_allocate_in(class_of(bytes));
        }
        void* try_allocate_in(std::size_t c) noexcept {
            if (!native_pool || (native.next[c] == native.end[c] && !take_run(c))) return nullptr;
            return bump(c);
        }

        static unsigned char* empty_block() noexcept { return empty_; }

    private:
#if defined(NEURA_HEAP_ADDRESS_SANITIZER) && !defined(NEURA_HEAP_POOL_UNDER_SANITIZERS)
        static constexpr bool pooled = false;
#else
        static constexpr bool pooled = true;
#endif
#if defined(NEURA_HEAP_ADDRESS_SANITIZER)
        static constexpr bool native_pool = false;
#else
        static constexpr bool native_pool = pooled;
#endif
        // Size classes: every 8 bytes up to 128, every 16 up to 256, then
        // four per doubling up to 2 KiB. A class wastes at most 1/8 of a
        // block above 128 bytes; an object's header and fields are a
        // multiple of 8, so small objects waste nothing.
        static constexpr std::size_t largest = 2048;
        static constexpr std::size_t chunk_bytes = std::size_t{64} * 1024;
        // The part of a chunk that is allocated. WebAssembly's chunks are
        // aligned one by one from memory that only grows: were they whole,
        // the allocator's words between two would push the second to the
        // next multiple but one, and half of the memory would lie unused.
#if defined(NEURA_WASM_RUNTIME)
        static constexpr std::size_t chunk_used = chunk_bytes - 64;
#else
        static constexpr std::size_t chunk_used = chunk_bytes;
#endif
#if !defined(NEURA_HEAP_ADDRESS_SANITIZER) && !defined(NEURA_WASM_RUNTIME)
        // Groups that ended heaps leave to the next heap of the thread: a
        // heap that has to map one touches each of its pages anew.
        struct TlsGroupCache {
            std::array<unsigned char*, 4> groups{};
            std::size_t count = 0;
            ~TlsGroupCache() {
                while (count != 0) delete_group(groups[--count]);
            }
        };
#endif
        // The last class is for the entries of lists alone, whose size
        // another class has too: the class of a block then tells whether its
        // entry can own another block.
        static constexpr std::size_t list_class = allocator_class_count - 1;
        static constexpr std::array<std::uint16_t, allocator_class_count> sizes{
            8,   16,  24,  32,  40,  48,  56,  64,  72,   80,   88,   96,   104,  112,  120,  128,  144,  160,
            176, 192, 208, 224, 240, 256, 320, 384, 448, 512, 640, 768, 896, 1024, 1280, 1536, 1792, 2048,
            sizeof(ListEntry)};
        static constexpr std::array<std::uint8_t, largest / 8 + 1> classes = [] {
            std::array<std::uint8_t, largest / 8 + 1> table{};
            std::size_t c = 0;
            for (std::size_t i = 0; i < table.size(); ++i) {
                while (sizes[c] < i * 8) ++c;
                table[i] = static_cast<std::uint8_t>(c);
            }
            return table;
        }();
        static constexpr std::size_t class_of(std::size_t bytes) { return classes[(bytes + 7) / 8]; }

        // A chunk starts at a multiple of its size with a header that names
        // the class of its blocks, so an address alone tells a block's
        // class. The blocks follow the header.
        static constexpr std::size_t chunk_header = 64;
        // After the class, the chunk's number in the order of chunks_, which
        // unlike its address is the same in every run; then, while
        // FreeRuns joins runs, the chunk's own and the next such chunk.
        static constexpr std::size_t chunk_number = 4;
        static constexpr std::size_t chunk_runs = 8;
        struct ChunkRuns {
            const void* head = nullptr;
            unsigned char* next = nullptr;
        };
        static_assert(chunk_runs + sizeof(ChunkRuns) <= chunk_header);
        // A class's runs are joined when a sweep left at least join_runs of
        // them with fewer than join_blocks blocks each on average. Fewer
        // runs, or longer ones, are taken too seldom to pay for it.
        static constexpr std::size_t join_runs = 16;
        static constexpr std::size_t join_blocks = 64;
        static unsigned char* chunk_of(const unsigned char* block) noexcept {
            return const_cast<unsigned char*>(block) - reinterpret_cast<std::uintptr_t>(block) % chunk_bytes;
        }
        static std::size_t chunk_class(const void* block) noexcept {
            const auto at = reinterpret_cast<std::uintptr_t>(block);
            return *reinterpret_cast<const std::uint32_t*>(at - at % chunk_bytes);
        }

        // Chunks are allocated a group at a time and handed out in address
        // order; a chunk not handed out yet is untouched. Allocated one by
        // one, an aligned chunk costs a mapping of its own and two page
        // faults for the allocator's words around it. WebAssembly's memory
        // is not provided on first touch, so a group there is one chunk.
        // On Linux a heap that already has small_groups takes each further
        // group as one large page (util::huge_page_threshold).
#if defined(NEURA_WASM_RUNTIME)
        static constexpr std::size_t group_chunks = 1;
#else
        static constexpr std::size_t group_chunks = 12;
#endif
        static unsigned char* new_group() {
            return static_cast<unsigned char*>(::operator new((group_chunks - 1) * chunk_bytes + chunk_used, std::align_val_t{chunk_bytes}));
        }
        static void delete_group(unsigned char* group) noexcept {
            ::operator delete(group, std::align_val_t{chunk_bytes});
        }
        static constexpr std::size_t small_groups =
            (util::huge_page_threshold + group_chunks * chunk_bytes - 1) / (group_chunks * chunk_bytes);
        void add_group() {
#ifdef NEURA_HEAP_FLAT_TABLE
            if (groups_.size() >= small_groups) {
                groups_.push_back(nullptr);
                auto* page = static_cast<unsigned char*>(util::map_huge_page());
                if (page == nullptr) {
                    groups_.pop_back();
                    throw std::bad_alloc();
                }
                groups_.back() = page;
                group_next_ = page;
                group_end_ = page + util::huge_page_bytes;
                return;
            }
#endif
            ChunkReserve group;
#if !defined(NEURA_HEAP_ADDRESS_SANITIZER) && !defined(NEURA_WASM_RUNTIME)
            if (auto* tls = detail::thread_cache<TlsGroupCache>(); tls && tls->count != 0)
                group.reset(tls->groups[--tls->count]);
#endif
            if (!group) group.reset(new_group());
            groups_.push_back(group.get());
            group_next_ = group.release();
            group_end_ = group_next_ + group_chunks * chunk_bytes;
        }

        // A class's free list is a list of runs, each of one or more free
        // blocks side by side. The first word of a run is the next run, the
        // second its end. A run of one block may have room for the first
        // word only, and has bit 0 of its name set instead.
        static void* as_run(void* start, bool single) noexcept {
            return reinterpret_cast<void*>(reinterpret_cast<std::uintptr_t>(start) | (single ? 1U : 0U));
        }
        static unsigned char* run_start(const void* run) noexcept {
            return reinterpret_cast<unsigned char*>(reinterpret_cast<std::uintptr_t>(run) & ~std::uintptr_t{1});
        }
        static void* run_word(const void* run, std::size_t at) noexcept {
            // Temporarily expose the word of a pooled free block.
            void* word = nullptr;
            const auto* from = run_start(run) + at * sizeof word;
            unpoison(from, sizeof word);
            std::memcpy(&word, from, sizeof word);
            poison(from, sizeof word);
            return word;
        }
        static const void* free_successor(const void* run) noexcept { return run_word(run, 0); }
        static const unsigned char* run_end(const void* run, std::size_t c) noexcept {
            if ((reinterpret_cast<std::uintptr_t>(run) & 1U) != 0) return run_start(run) + sizes[c];
            return static_cast<const unsigned char*>(run_word(run, 1));
        }

        // Takes the first run of the class's free list as its bump range,
        // which is used up. False when the list is empty.
        bool take_run(std::size_t c) noexcept {
            const auto* run = native.free[c];
            if (!run) return false;
            native.next[c] = run_start(run);
            native.end[c] = const_cast<unsigned char*>(run_end(run, c));
            native.free[c] = const_cast<void*>(free_successor(run));
            return true;
        }

        void* bump(std::size_t c) noexcept {
            void* block = native.next[c];
            native.next[c] += sizes[c];
            unpoison(block, sizes[c]);
            prefetch_free(block);
            return block;
        }

        void add_chunk(std::size_t c) {
            const bool hit = static_cast<bool>(reserve_);
            unsigned char* chunk = nullptr;
            if (hit) {
                reserved_.push_back(std::move(reserve_));
                chunk = reserved_.back().get();
            } else {
                if (group_next_ == group_end_) add_group();
                chunk = group_next_;
                group_next_ += chunk_bytes;
            }
            chunks_.push_back(chunk);
            if (reserve_enabled_) {
                ++stats_.chunk_refills;
                if (hit) ++stats_.reserve_hits;
            }
            const auto slot = static_cast<std::uint32_t>(c);
            std::memcpy(chunk, &slot, sizeof slot);
            const auto number = static_cast<std::uint32_t>(chunks_.size() - 1);
            std::memcpy(chunk + chunk_number, &number, sizeof number);
            const ChunkRuns none{};
            std::memcpy(chunk + chunk_runs, &none, sizeof none);
            poison(chunk + chunk_header, chunk_used - chunk_header);
            native.next[c] = chunk + chunk_header;
            native.end[c] = native.next[c] + (chunk_used - chunk_header) / sizes[c] * sizes[c];
#ifndef NEURA_WASM_RUNTIME
            if (saved_) {
                // Keep the first chunk of a previously unused class. A
                // second chunk needs the normal free list to retain both.
                if (saved_->end[c]) {
                    saved_.reset();
                } else {
                    saved_->next[c] = native.next[c];
                    saved_->end[c] = native.end[c];
                }
            }
#endif
        }

        // Swept free blocks have usually left the cache: start loading the
        // memory the next allocations of the class will take, which follows
        // `block` in its run. Prefetching never faults and
        // does nothing observable, whatever the address.
        static constexpr std::int32_t prefetch_distance = 1024;
        static void prefetch_free(const void* block) noexcept {
#if !defined(NEURA_HEAP_ADDRESS_SANITIZER) && (defined(__GNUC__) || defined(__clang__))
            __builtin_prefetch(reinterpret_cast<const void*>(reinterpret_cast<std::uintptr_t>(block) + prefetch_distance), 1, 3);
#else
            static_cast<void>(block);
#endif
        }

        static void poison(const void* block, std::size_t bytes) {
#if defined(NEURA_HEAP_ADDRESS_SANITIZER)
            ASAN_POISON_MEMORY_REGION(block, bytes);
#else
            static_cast<void>(block);
            static_cast<void>(bytes);
#endif
        }
        static void unpoison(const void* block, std::size_t bytes) {
#if defined(NEURA_HEAP_ADDRESS_SANITIZER)
            ASAN_UNPOISON_MEMORY_REGION(block, bytes);
#else
            static_cast<void>(block);
            static_cast<void>(bytes);
#endif
        }

        alignas(8) static inline unsigned char empty_[8]{};

        std::vector<unsigned char*> chunks_;  // in use, whatever they came from
        std::vector<unsigned char*> groups_;
        unsigned char* group_next_ = nullptr;  // the untouched chunks of the last group
        unsigned char* group_end_ = nullptr;
        ChunkReserve reserve_;
        std::vector<ChunkReserve> reserved_;  // the chunks taken from the reserve
        AllocationStats stats_;
        bool reserve_enabled_ = false;

    public:
        // The free lists and bump ranges of the size classes, and the heap's
        // last handle: the words native code allocates with
        // (native_allocator()).
        NativeAllocator native{};

    private:
#ifndef NEURA_WASM_RUNTIME
        std::unique_ptr<NativeAllocator> saved_;
#endif
        friend class Heap;
    };

#ifndef NEURA_WASM_RUNTIME
    // Only pooled storage allocated since the checkpoint can disappear
    // without visiting each handle. The usual reset takes over permanently
    // if an entry needs separate disposal or the run spans multiple pages.
    bool rewind_pool(Watermark kept, std::size_t first, std::size_t last) noexcept {
        auto* page = first < pages_.size() ? pages_[first] : nullptr;
        if (!page || first != last || blocks_.saved_->last != kept.last || page->irregular ||
            widened_array_ || track_gc_writes_) {
            blocks_.saved_.reset();
            return false;
        }
        const auto begin = (kept.last & page_mask) + 1;
        const auto end = (blocks_.native.last & page_mask) + 1;
        std::fill(page->entries + begin, page->entries + end, nullptr);
        page->marks.fill(0);
        page->marked = 0;
        page->counts = kept.counts;
        blocks_.native = *blocks_.saved_;
        return true;
    }
#endif

    // The block of an object, or of an array, text, or bytes entry whose
    // `length` elements are inline at `width`.
    static constexpr std::size_t object_bytes(std::size_t fields) {
        const auto words = detail::add_elements(fields, initialized_words(fields), detail::addressable_bytes / 8);
        return detail::allocation_bytes(words, 8, sizeof(ObjectEntry));
    }
    static std::size_t inline_bytes(std::size_t length, ElementWidth width) {
        return detail::allocation_bytes(length, static_cast<std::size_t>(width), sizeof(ArrayEntry));
    }

    // A new object block with no field initialized and every field zero.
    ObjectEntry* new_object(std::uint32_t layout, std::size_t fields) {
        auto* item = new (blocks_.allocate(object_bytes(fields))) ObjectEntry{};
        item->head = {EntryKind::Object, 0, {.initialized = {}}, layout, fields};
        const auto words = initialized_words(fields) + fields;
        if (words != 0) std::memset(static_cast<void*>(item + 1), 0, words * 8);
        return item;
    }

    // Tells AddressSanitizer that a list buffer of `capacity` elements of
    // `width` bytes holds `from` elements and will now hold `to`: the elements
    // below `to` are addressable and the rest of the buffer is not. A buffer
    // that is new, or about to be freed, is addressable throughout, which is
    // `capacity` elements. The buffer starts and ends on eight bytes.
    static void annotate_list(const unsigned char* data, std::size_t capacity, std::size_t width, std::size_t from,
                              std::size_t to) {
#if defined(NEURA_HEAP_ANNOTATE_LISTS)
        // The sanitizer's granule is eight bytes, and a buffer of narrow
        // elements may end inside one: the last partial granule stays
        // addressable.
        const auto end = capacity * width / 8 * 8;
        const auto old_mid = std::min(from * width, end);
        const auto new_mid = std::min(to * width, end);
        if (end == 0 || old_mid == new_mid) return;
        __sanitizer_annotate_contiguous_container(data, data + end, data + old_mid, data + new_mid);
#else
        static_cast<void>(data);
        static_cast<void>(capacity);
        static_cast<void>(width);
        static_cast<void>(from);
        static_cast<void>(to);
#endif
    }

    // The same for the buffer of `item` as it is: `from` elements to `to`.
    static void annotate_list(const ListEntry& item, std::size_t from, std::size_t to) {
        annotate_list(item.array.data, static_cast<std::size_t>(item.capacity),
                      static_cast<std::size_t>(item.array.head.widths.storage), from, to);
    }

    static void copy_elements(ArrayEntry* item, std::span<const std::uint64_t> elements) noexcept {
        const auto storage = item->head.widths.storage;
        if (storage == ElementWidth::W8) {
            if (!elements.empty()) std::memcpy(item->data, elements.data(), elements.size() * 8);
        } else {
            const auto s = static_cast<std::size_t>(storage);
            for (std::size_t i = 0; i < elements.size(); ++i) store(elements[i], item->data + i * s, storage);
        }
    }

    // Whether new_byte_list has its blocks. No other block has a list entry's
    // class, so the bytes' block leaves that answer as it is.
    bool can_create_byte_list(std::size_t length) const noexcept {
        return blocks_.can_allocate_in(Blocks::list_class) && (length == 0 || blocks_.can_allocate_fast(length));
    }
    // create_byte_collection of a list whose blocks and handle are at hand.
    std::uint64_t new_byte_list(std::uint32_t type, std::string_view bytes) noexcept {
        auto* data = static_cast<unsigned char*>(bytes.empty() ? blocks_.empty_block() : blocks_.try_allocate_fast(bytes.size()));
        auto* list = new (blocks_.try_allocate_in(Blocks::list_class)) ListEntry{};
        list->array.head = {EntryKind::List, 0, {{ElementWidth::W1, ElementWidth::W1}}, type, bytes.size()};
        list->array.data = data;
        list->capacity = Blocks::usable(bytes.size());
        annotate_list(*list, list->capacity, bytes.size());
        if (!bytes.empty()) std::memcpy(data, bytes.data(), bytes.size());
        return store_new(&list->array.head);
    }

    // A new array (inline) or list (with a buffer of at least `length`
    // elements) of `length` elements stored at `storage`, not yet written.
    ArrayEntry* new_collection(EntryKind kind, std::uint32_t type, ElementWidth declared, ElementWidth storage,
                               std::size_t length) {
        if (kind == EntryKind::List) {
            const auto w = static_cast<std::size_t>(storage);
            const auto bytes = Blocks::usable(detail::allocation_bytes(length, w));
            auto* data = static_cast<unsigned char*>(blocks_.allocate(bytes));
            void* block = nullptr;
            try {
                block = blocks_.allocate_list_entry();
            } catch (...) {
                blocks_.deallocate(data, bytes);
                throw;
            }
            auto* item = new (block) ListEntry{};
            item->array.head = {kind, 0, {{declared, storage}}, type, length};
            item->array.data = data;
            item->capacity = bytes / w;
            annotate_list(*item, item->capacity, length);
            return &item->array;
        }
        auto* item = new (blocks_.allocate(inline_bytes(length, storage))) ArrayEntry{};
        item->head = {kind, inline_flag, {{declared, storage}}, type, length};
        item->data = reinterpret_cast<unsigned char*>(item + 1);
        return item;
    }

    // Moves the elements of an array or list to eight-byte storage. The
    // header stays; a list keeps its capacity, an array's inline elements
    // are left unused until it is freed.
    NEURA_HEAP_OUT_OF_LINE void widen(Ref ref) {
        auto& item = sequence(ref);
        const auto from = item.head.widths.storage;
        const auto length = static_cast<std::size_t>(item.head.count);
        const bool is_list = item.head.kind == EntryKind::List;
        const auto capacity = is_list ? static_cast<std::size_t>(list(ref).capacity) : length;
        auto* data = static_cast<unsigned char*>(blocks_.allocate(detail::allocation_bytes(capacity, 8)));
        const auto s = static_cast<std::size_t>(from);
        for (std::size_t i = 0; i < length; ++i) store(load(item.data + i * s, from), data + i * 8, ElementWidth::W8);
        if (is_list) {
            annotate_list(item.data, capacity, s, length, capacity);
            annotate_list(data, capacity, 8, capacity, length);
            blocks_.deallocate(item.data, capacity * s);
        }
        if (!is_list) widened_array_ = true;
        item.head.flags &= static_cast<std::uint8_t>(~inline_flag);
        item.data = data;
        item.head.widths.storage = ElementWidth::W8;
    }

    // Gives a full list room for at least one more element: at least twice
    // the capacity, and at least four elements.
    NEURA_HEAP_OUT_OF_LINE void grow(ListEntry& item) {
        grow(item, detail::add_elements(static_cast<std::size_t>(item.array.head.count), 1,
                                       detail::addressable_bytes));
    }

    NEURA_HEAP_OUT_OF_LINE void grow(ListEntry& item, std::size_t requested) {
        const auto w = static_cast<std::size_t>(item.array.head.widths.storage);
        const auto capacity = static_cast<std::size_t>(item.capacity);
        note_gc_write(Ref{&item.array.head});
        // Capacity is host memory only. Cells count elements.
        const auto grown = detail::grow_capacity(capacity, requested, initial_list_capacity(w),
                                                 detail::addressable_bytes / w);
        const auto bytes = Blocks::usable(detail::allocation_bytes(grown, w));
        const auto length = static_cast<std::size_t>(item.array.head.count);
        annotate_list(item.array.data, capacity, w, length, capacity);
        auto* data = static_cast<unsigned char*>(blocks_.reallocate(item.array.data, capacity * w, bytes, length * w));
        item.array.data = data;
        item.capacity = bytes / w;
        annotate_list(item, item.capacity, length);
    }

    void ensure_flat() noexcept {
        if (flat_tried_) return;
        flat_tried_ = true;
#ifdef NEURA_HEAP_FLAT_TABLE
        void* mapped = acquire_flat_table();
        if (mapped != MAP_FAILED) {
            flat_ = static_cast<Entry**>(mapped);
            // The first page may already contain live entries and holes.
            // We map before reserving the second page or entering native code.
            for (std::size_t page = 0; page < pages_.size(); ++page) {
                auto* stored = pages_[page];
                if (!stored) continue;
                auto* slots = std::exchange(stored->entries, flat_ + (page << page_bits));
                std::copy_n(slots, page_size, stored->entries);
                std::fill_n(slots, page_size, nullptr);
            }
            // The record names the table from here on, whether or not the
            // caller's next allocation succeeds (a failed adoption keeps a
            // heap that check() accepts).
            publish_handle_table();
        }
#endif
    }

    void publish_handle_table() noexcept {
        handle_table_.pages = pages_.data();
        handle_table_.count = pages_.size();
        handle_table_.flat = flat_;
        handle_table_.flat_limit =
            flat_ ? std::min<std::uint64_t>(static_cast<std::uint64_t>(pages_.size()) << page_bits, flat_capacity_) : 0;
#ifdef NEURA_HEAP_FLAT_TABLE
        flat_high_ = std::max(flat_high_, handle_table_.flat_limit);
#endif
    }

#ifdef NEURA_HEAP_FLAT_TABLE
    // Released flat tables kept for the next heap. A short-lived heap (one
    // request of a server, one test) touches a few pages of its 2 GiB
    // reservation; mapping and unmapping the reservation for each one costs
    // page-table teardown and, in a threaded process, a TLB shootdown on
    // every CPU that runs one of its threads. A table whose written prefix
    // is small is zeroed and kept instead. The pool is bounded and shared by
    // every heap of the process. It takes no memory of its own: a heap that
    // ends, or that starts without memory left, has no way to report that.
    static constexpr std::size_t max_pooled_flat_tables = 64;
    struct FlatTablePool {
        std::mutex lock;
        std::size_t count = 0;
        std::array<void*, max_pooled_flat_tables> tables{};

        void* take() noexcept {
            std::lock_guard guard(lock);
            return count == 0 ? nullptr : tables[--count];
        }
        bool full() noexcept {
            std::lock_guard guard(lock);
            return count == tables.size();
        }
        // False when the pool is full: the table is still the caller's.
        bool put(void* table) noexcept {
            std::lock_guard guard(lock);
            if (count == tables.size()) return false;
            tables[count++] = table;
            return true;
        }
    };
    static constexpr std::uint64_t max_pooled_flat_bytes = std::uint64_t{4} << 20;
    static FlatTablePool& flat_table_pool() noexcept {
        // Heaps may outlive static destruction.
        static_assert(std::is_trivially_destructible_v<FlatTablePool>);
        static constinit FlatTablePool pool;
        return pool;
    }
    struct TlsFlatCache {
        void* table = nullptr;
        ~TlsFlatCache() {
            if (!table) return;
            if (!flat_table_pool().put(table)) ::munmap(table, flat_capacity * sizeof(Entry*));
            table = nullptr;
        }
    };
    static void* acquire_flat_table() noexcept {
        if (auto* tls = detail::thread_cache<TlsFlatCache>(); tls && tls->table != nullptr) {
            return std::exchange(tls->table, nullptr);
        }
        if (auto* table = flat_table_pool().take()) return table;
        void* mapped = ::mmap(nullptr, flat_capacity * sizeof(Entry*), PROT_READ | PROT_WRITE,
                              MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (mapped == MAP_FAILED) return mapped;
        // Where huge pages are always on, the first handle would fault
        // and zero a whole huge page for every heap, most of which stay
        // small. The start of the table takes small pages. Past it, handles
        // are never reused, so a growing heap writes a fresh stretch of the
        // table every 512 handles: ask for huge pages there, one fault per
        // 262,144 handles where the system grants them on request.
        (void)::madvise(mapped, flat_small_page_bytes, MADV_NOHUGEPAGE);
        (void)::madvise(static_cast<char*>(mapped) + flat_small_page_bytes,
                        flat_capacity * sizeof(Entry*) - flat_small_page_bytes, MADV_HUGEPAGE);
        return mapped;
    }
    // `written` bounds the entries ever written: every store goes below the
    // largest published flat_limit.
    static void release_flat_table(Entry** table, std::uint64_t capacity, std::uint64_t written) noexcept {
        const auto bytes = written * sizeof(Entry*);
        // The next heap expects a table of flat_capacity handles.
        if (capacity == flat_capacity && bytes <= max_pooled_flat_bytes) {
            if (auto* tls = detail::thread_cache<TlsFlatCache>(); tls && tls->table == nullptr) {
                std::memset(table, 0, static_cast<std::size_t>(bytes));
                tls->table = table;
                return;
            }
            if (auto& pool = flat_table_pool(); !pool.full()) {
                // A pooled table is all null, as a fresh mapping is.
                std::memset(table, 0, static_cast<std::size_t>(bytes));
                if (pool.put(table)) return;
            }
        }
        ::munmap(table, capacity * sizeof(Entry*));
    }
    // The table takes small pages from its start up to handle page `end`, which
    // is on a 2 MiB border.
    void take_small_pages(std::size_t end) noexcept {
        if (end <= flat_small_until_) return;
        (void)::madvise(flat_ + (flat_small_until_ << page_bits), (end - flat_small_until_) * page_size * sizeof(Entry*),
                        MADV_NOHUGEPAGE);
        flat_small_until_ = end;
    }
    // Copies the slots of every handle page there is into a larger table. The
    // old one gives its memory back behind the copy, so that both together
    // take little more than one. Past the new mapping nothing can fail.
    bool move_flat_table() noexcept {
        constexpr std::size_t before = flat_capacity * sizeof(Entry*), after = extended_flat_capacity * sizeof(Entry*);
        void* mapped = ::mmap(nullptr, after, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (mapped == MAP_FAILED) return false;
        auto* const old = std::exchange(flat_, static_cast<Entry**>(mapped));
        flat_capacity_ = extended_flat_capacity;
        // The handles so far have all been assigned, and few may be left: small
        // pages for them, up to the last stretch that does not need its memory
        // whole. The rest asks for huge pages as a new table does.
        constexpr auto moved = static_cast<std::size_t>(flat_capacity >> page_bits);
        constexpr std::size_t stretch = flat_first_stretch;
        auto small = moved;
        while (small != 0 && small <= pages_.size() &&
               std::all_of(pages_.data() + small - stretch, pages_.data() + small, [](const Page* page) { return page != nullptr; }))
            small -= stretch;
        flat_small_until_ = 0;
        (void)::madvise(mapped, after, MADV_HUGEPAGE);
        take_small_pages(small);
        const auto covered = std::min<std::uint64_t>(pages_.size(), extended_flat_capacity >> page_bits);
        for (std::size_t page = 0; page < covered; ++page) {
            if (page != 0 && page <= moved && page % stretch == 0)
                (void)::madvise(old + ((page - stretch) << page_bits), flat_small_page_bytes, MADV_DONTNEED);
            auto* stored = pages_[page];
            if (!stored) continue;
            auto* slots = std::exchange(stored->entries, flat_ + (page << page_bits));
            std::copy_n(slots, page_size, stored->entries);
            // An array of the page's own is kept for another page, all null.
            if (page >= moved) std::fill_n(slots, page_size, nullptr);
        }
        ::munmap(old, before);
        publish_handle_table();
        return true;
    }
#endif

#if !defined(NEURA_HEAP_ADDRESS_SANITIZER) && !defined(NEURA_WASM_RUNTIME)
    static constexpr std::size_t max_tls_pages = 32;
    struct TlsPageCache {
        std::array<Page*, max_tls_pages> pages{};
        std::size_t count = 0;
        ~TlsPageCache() {
            while (count != 0) delete pages[--count];
        }
        bool put(Page* page) noexcept {
            if (count == pages.size()) return false;
            pages[count++] = page;
            return true;
        }
    };
#endif

    // The record of handle page `index`, with every slot null: its slots are
    // the page's stretch of the flat table, or an array of its own.
    Page* acquire_page(std::size_t index) {
        std::unique_ptr<Page> page;
        if (!free_pages_.empty()) {
            page.reset(free_pages_.back());
            free_pages_.pop_back();
#if !defined(NEURA_HEAP_ADDRESS_SANITIZER) && !defined(NEURA_WASM_RUNTIME)
        } else if (auto* tls = detail::thread_cache<TlsPageCache>(); tls && tls->count != 0) {
            page.reset(tls->pages[--tls->count]);
#endif
        } else {
            page = std::make_unique<Page>();
        }
        if (flat_ && index < (flat_capacity_ >> page_bits)) {
            page->entries = flat_ + (index << page_bits);
        } else {
            if (!page->own) page->own = new Entry*[page_size]();
            page->entries = page->own;
        }
        return page.release();
    }

    void recycle_page(Page* page) noexcept {
        if (!page) return;
#ifndef NEURA_HEAP_ADDRESS_SANITIZER
        if (free_pages_.size() < max_free_pages) {
            page->entries = nullptr;
            page->counts = 0;
            page->irregular = false;
#ifndef NEURA_WASM_RUNTIME
            page->marks.fill(0);
            page->marked = 0;
            page->charge = 0;
#endif
            try {
                free_pages_.push_back(page);
                return;
            } catch (const std::bad_alloc&) {
                // Kept only to be used again: without memory for the list
                // the page goes too.
            }
        }
#endif
        delete page;
    }

    struct DeadFlatRun {
        Heap* heap;
        std::size_t start = 0;
        std::size_t end = 0;

        void note(std::size_t page) noexcept {
#ifdef NEURA_HEAP_FLAT_TABLE
            if (!heap->flat_) return;
            if (end == 0) {
                start = page;
                end = page + 1;
            } else if (page == end) {
                ++end;
            } else {
                flush();
                start = page;
                end = page + 1;
            }
#else
            static_cast<void>(page);
#endif
        }

        void flush() noexcept {
            if (end != 0) heap->release_flat_pages(start, end);
            start = end = 0;
        }
    };

    // The handle pages from `start` to `end` are gone: returns their stretch
    // of the flat table to the system. Handles are not assigned again, so
    // nothing else would. A page of the system's holds the slots of several
    // handle pages and goes with the last of them, whichever collections or
    // frees they went in, so that it stays only while one of them has an entry
    // or is still being filled. Its slots are null before and after.
    //
    // A table within its first stretch of 2 MiB keeps its pages: the heap's end
    // would write them all again to hand the table on (release_flat_table).
    // Once the handles have left that stretch, what is free in it goes back
    // together, and from then on each part as it becomes free.
    void release_flat_pages(std::size_t start, std::size_t end) noexcept {
#ifdef NEURA_HEAP_FLAT_TABLE
        if (!flat_) return;
        if (!flat_returns_) {
            if ((blocks_.native.last >> page_bits) < flat_first_stretch) return;
            flat_returns_ = true;
            for (std::size_t page = 0; page < flat_first_stretch;) {
                auto until = page;
                while (until < flat_first_stretch && !pages_[until]) ++until;
                if (until > page) return_flat_pages(page, until);
                page = until + 1;
            }
            if (end <= flat_first_stretch) return;
        }
        return_flat_pages(start, end);
#else
        static_cast<void>(start);
        static_cast<void>(end);
#endif
    }

#ifdef NEURA_HEAP_FLAT_TABLE
    void return_flat_pages(std::size_t start, std::size_t end) noexcept {
        static const std::size_t together =
            std::max<std::size_t>(1, static_cast<std::size_t>(std::max(0L, ::sysconf(_SC_PAGESIZE))) / (page_size * sizeof(Entry*)));
        const auto gone = [this](std::size_t from, std::size_t to) {
            for (to = std::min(to, pages_.size()); from < to; ++from) {
                if (pages_[from]) return false;
            }
            return true;
        };
        const auto below = start & ~(together - 1);
        const auto above = (end + together - 1) & ~(together - 1);
        const auto first = gone(below, start) ? below : below + together;
        const auto last = std::min(gone(end, above) ? above : above - together,
                                   static_cast<std::size_t>(flat_capacity_ >> page_bits));
        if (last > first) {
            // The system joins the pages of a stretch that asks for huge
            // pages again, those that went back included.
            constexpr std::size_t stretch = flat_first_stretch;
            static_assert((flat_capacity >> page_bits) % stretch == 0 && (extended_flat_capacity >> page_bits) % stretch == 0);
            take_small_pages((last + stretch - 1) & ~(stretch - 1));
            ::madvise(flat_ + (first << page_bits), (last - first) * page_size * sizeof(Entry*), MADV_DONTNEED);
        }
    }
#endif

    // Makes sure the page of handle last_handle() + 1 exists, before the
    // entry's blocks are allocated, so that store_new() cannot fail.
    bool next_page_exists() const noexcept {
        const auto page = (blocks_.native.last + 1) >> page_bits;
        return page < pages_.size() && pages_[page] != nullptr;
    }

    void reserve_handle() {
        const auto page = (blocks_.native.last + 1) >> page_bits;
        if (page != 0) ensure_flat();
        if (page >= pages_.size()) {
            if (page >= pages_.max_size()) throw std::bad_array_new_length();
            pages_.resize(static_cast<std::size_t>(page) + 1);
            publish_handle_table();
        }
        auto& stored = pages_[page];
        if (!stored) {
            live_pages_.push_back(static_cast<std::size_t>(page));
            try {
                stored = acquire_page(static_cast<std::size_t>(page));
                if (blocks_.reserve_enabled_) ++blocks_.stats_.page_refills;
            } catch (...) {
                live_pages_.pop_back();
                throw;
            }
            if (prefetch_handle_limit_ != 0 && blocks_.native.last >= 4'095)
                reserve_future_handle_pages(static_cast<std::size_t>(page));
        }
    }

    // Reduces exits from a native allocation loop when it reaches the next
    // handle page. At most prefetch_ahead_ zeroed pages ahead; failure to
    // reserve any of them must not affect the required current allocation.
    void reserve_future_handle_pages(std::size_t current) {
        const auto max_page = std::min<std::uint64_t>(prefetch_handle_limit_ >> page_bits,
                                                      pages_.max_size() - 1);
        if (current >= max_page) return;
        const auto spare = static_cast<std::size_t>(std::min<std::uint64_t>(prefetch_ahead_, max_page - current));
        if (live_pages_.size() > live_pages_.max_size() - spare) return;
        try {
            if (current + 1 + spare > pages_.size()) pages_.resize(current + 1 + spare);
            publish_handle_table();
            for (std::size_t page = current + 1; page <= current + spare; ++page) {
                if (pages_[page]) break;
                Page* entry = acquire_page(page);
                try {
                    live_pages_.push_back(page);
                } catch (...) {
                    recycle_page(entry);
                    throw;
                }
                pages_[page] = entry;
                if (blocks_.reserve_enabled_) ++blocks_.stats_.page_refills;
            }
        } catch (const std::bad_alloc&) {
            // The page for the requested handle has already been made.
        }
    }

    // Removes the indices of released pages from live_pages_.
    void compact_pages() {
        std::erase_if(live_pages_, [this](std::size_t page) { return !pages_[page]; });
        released_pages_ = 0;
    }

    // Stores an entry under handle last_handle() + 1, whose page
    // reserve_handle() made.
    std::uint64_t store_new(Entry* item) {
        note_gc_write(Ref{item});
        const auto handle = blocks_.native.last + 1;
        auto& stored = *pages_[handle >> page_bits];
        stored.entries[handle & page_mask] = item;
#ifndef NEURA_WASM_RUNTIME
        if (track_gc_writes_) stored.charge += Page::contribution(item);
#endif
        stored.enter(item);
        if (!regular(item)) stored.irregular = true;
        blocks_.native.last = handle;
        return handle;
    }

    // Frees the entry's block and any buffer it owns.
    void release(Entry* item, detail::RetiredBlocks* retired = nullptr) {
        dispose(item, [&](void* block, std::size_t bytes) { blocks_.deallocate(block, bytes, retired); });
    }

    template<class Free>
    static void dispose(Entry* item, const Free& deallocate) noexcept {
        switch (item->kind) {
        case EntryKind::Object:
            deallocate(item, object_bytes(static_cast<std::size_t>(item->count)));
            return;
        case EntryKind::List: {
            auto* l = reinterpret_cast<ListEntry*>(item);
            annotate_list(*l, static_cast<std::size_t>(item->count), static_cast<std::size_t>(l->capacity));
            deallocate(l->array.data, static_cast<std::size_t>(l->capacity) * static_cast<std::size_t>(item->widths.storage));
            deallocate(item, sizeof(ListEntry));
            return;
        }
        case EntryKind::Array:
            if ((item->flags & adopted_wide_flag) != 0) {
                // Payload did not come from Blocks. Reclaim it with its
                // allocator even when the header is queued to the reclaimer.
                delete[] reinterpret_cast<std::uint64_t*>(reinterpret_cast<ArrayEntry*>(item)->data);
                deallocate(item, sizeof(ArrayEntry));
                return;
            }
            if ((item->flags & inline_flag) == 0) {
                const auto length = static_cast<std::size_t>(item->count);
                deallocate(reinterpret_cast<ArrayEntry*>(item)->data, length * 8);
                deallocate(item, inline_bytes(length, item->widths.declared));
                return;
            }
            break;
        case EntryKind::Text:
        case EntryKind::Bytes:
            break;
        }
        deallocate(item, inline_bytes(static_cast<std::size_t>(item->count), item->widths.storage));
    }

    bool clear_mark(std::uint64_t handle, Entry* item) {
        if (shared_handle(handle)) return std::exchange(storage_aliases_.at(handle).marked, false);
        const bool marked = (item->flags & marked_flag) != 0;
        item->flags &= static_cast<std::uint8_t>(~marked_flag);
        return marked;
    }

    // Whether `handle` shares its entry with another live handle.
    bool shared_handle(std::uint64_t handle) const {
        if (storage_aliases_.empty()) return false;
        const auto alias = storage_aliases_.find(handle);
        return alias != storage_aliases_.end() && storage_groups_.at(alias->second.group).size() > 1;
    }

    void drop_handle(std::uint64_t handle, Entry* item, detail::RetiredBlocks* retired = nullptr) {
        if (storage_aliases_.empty()) {
            release(item, retired);
            return;
        }
        const auto alias = storage_aliases_.find(handle);
        if (alias == storage_aliases_.end()) {
            release(item, retired);
            return;
        }
        const auto group = storage_groups_.find(alias->second.group);
        storage_aliases_.erase(alias);
        std::erase(group->second, handle);
        if (group->second.empty()) {
            storage_groups_.erase(group);
            release(item, retired);
            return;
        }
        if (group->second.size() > 1) return;
        // One handle is left: it goes back to the entry's own mark bit. A
        // sweep runs in handle order, so a survivor it has not reached yet
        // carries its mark into the header.
        const auto survivor = group->second.front();
        auto& kept = storage_aliases_.at(survivor);
        if (std::exchange(kept.marked, false)) item->flags |= marked_flag;
        if (!kept.storage) {
            // An original handle alone is an ordinary handle again.
            storage_aliases_.erase(survivor);
            storage_groups_.erase(group);
        }
    }

    // Only for destruction. Blocks is about to return whole groups, so
    // putting their blocks on its free lists would write dead memory.
    // On a regular page without widened arrays, only a list can own a
    // second block. Its buffer may be larger than the pool can hold.
    void release_pooled_page(Page& page) {
        // A class has a non-null bump pointer from its first chunk on,
        // even when exhausted. List headers have a class of their own.
        if (blocks_.native.next[Blocks::list_class]) {
            for (auto* item : page.slots()) {
                if (!item || Blocks::chunk_class(item) != Blocks::list_class) continue;
                dispose(item, [this](void* block, std::size_t bytes) {
                    if (bytes > Blocks::largest) blocks_.deallocate(block, bytes);
                });
            }
        }
        // A cached page must have empty slots. The flat table is cleared
        // separately, in release_flat_table, before it can be reused.
        if (page.entries == page.own) std::fill_n(page.own, page_size, nullptr);
    }

    void release_all() {
#if !defined(NEURA_HEAP_ADDRESS_SANITIZER) && !defined(NEURA_WASM_RUNTIME)
        auto* tls = detail::thread_cache<TlsPageCache>();
#endif
        for (std::size_t page = 0; page < pages_.size(); ++page) {
            auto* stored = pages_[page];
            if (!stored) continue;
            if (stored->live() != 0) {
                if (Blocks::native_pool && !stored->irregular && !widened_array_ && storage_aliases_.empty()) {
                    release_pooled_page(*stored);
                } else {
                    for (std::size_t index = 0; index < page_size; ++index) {
                        if (auto* item = stored->entries[index]) {
                            drop_handle((static_cast<std::uint64_t>(page) << page_bits) | index, item);
                            stored->entries[index] = nullptr;
                        }
                    }
                }
                stored->counts = 0;
                stored->irregular = false;
#ifndef NEURA_WASM_RUNTIME
                stored->marks.fill(0);
                stored->marked = 0;
                stored->charge = 0;
#endif
            }
#if !defined(NEURA_HEAP_ADDRESS_SANITIZER) && !defined(NEURA_WASM_RUNTIME)
            if (tls && tls->put(stored)) continue;
#endif
            delete stored;
        }
    }

    // Handles index a two-level table of pages directly: a page is allocated
    // on first use (or in the opt-in reserve) and released once every
    // handle it can hold has been assigned and freed. An entry's header keeps its
    // address while the entry is live.
    static constexpr unsigned page_bits = 8;
    static constexpr std::size_t page_size = std::size_t{1} << page_bits;
    static constexpr std::uint64_t page_mask = page_size - 1;

    // Marking writes one cache line of a page.
    struct alignas(64) Page {
        // The slots of the page's handles, page_size of them: in the flat
        // table when that covers the page, else in `own`. A page that is
        // not in use has none, and `own` then holds only nulls.
        Entry** entries = nullptr;
        // How many slots are in use, and from bit 16 on the cells of those
        // entries that are not lists: what a list holds changes while it
        // lives, what the others count for does not.
        std::uint64_t counts = 0;
#ifndef NEURA_WASM_RUNTIME
        // The marks of a collection, a bit for each slot, and the counts of
        // the marked entries (mark_in_page()): all clear outside one.
        std::array<std::uint64_t, page_size / 64> marks{};
        std::uint64_t marked = 0;
        std::uint64_t charge = 0;
#endif
        // Deleted with the page. No std::unique_ptr: libstdc++'s does not have
        // standard layout for Clang, and the offsets of the page need it.
        Entry** own = nullptr;
        // An entry of the page has a block the size classes do not hold, or
        // more than one name: a sweep then looks at each entry of the page.
        bool irregular = false;
        Page() = default;
        ~Page() { delete[] own; }
        Page(const Page&) = delete;
        Page& operator=(const Page&) = delete;
        std::uint64_t live() const noexcept { return counts & 0xFFFFU; }
        std::uint64_t fixed_cells() const noexcept { return counts >> 16; }
        static std::uint64_t count_of(const Entry* item) noexcept {
            return 1 + (item->kind != EntryKind::List ? (1 + item->count) << 16 : 0);
        }
        void enter(const Entry* item) noexcept { counts += count_of(item); }
        void leave(const Entry* item) noexcept { counts -= count_of(item); }
        std::span<Entry*, page_size> slots() const noexcept { return std::span<Entry*, page_size>{entries, page_size}; }
#ifndef NEURA_WASM_RUNTIME
        // `charge` keeps the exact subtotal even on mixed pages. A list never
        // contributes, so changing its length needs no accounting. Once
        // the last excluded entry dies the page is eligible again.
        static std::uint64_t contribution(const Entry* item) noexcept {
            return item->kind != EntryKind::List && item->count < 4095 ? page_charge(1 + item->count) : 0;
        }
        bool fixed() const noexcept { return (charge >> 20) == live(); }
        std::uint64_t cells() const noexcept { return charge & ((1u << 20) - 1); }
        void forget(const Entry* item) noexcept { charge -= contribution(item); }
#else
        void forget(const Entry*) noexcept {}
#endif
    };
    static_assert(std::is_standard_layout_v<Page>);

    struct StorageAlias {
        // The original handle of the allocation, which names the group even
        // after the original handle is dropped.
        std::uint64_t group;
        bool storage;
        bool marked;
    };
    // Both are empty in programs that have never created a pointer. A group
    // lists the live handles of one retained allocation, original first,
    // then its storage handles in the order retained.
    std::map<std::uint64_t, StorageAlias> storage_aliases_;
    std::map<std::uint64_t, std::vector<std::uint64_t>> storage_groups_;

    Blocks blocks_;
    // Owns the pages it points to (null: a page that does not exist).
    std::vector<Page*> pages_;
    std::vector<Page*> free_pages_;
    static constexpr std::size_t max_free_pages = 256;
    // The handles a flat table has room for, first and once extended.
    static constexpr std::uint64_t flat_capacity = std::uint64_t{1} << 28;
    static constexpr std::uint64_t extended_flat_capacity = std::uint64_t{1} << 32;
    std::uint64_t flat_capacity_ = flat_capacity;
    bool flat_kept_ = false; // extending it has been tried
    // The start of the table takes small pages: this much at first, then all
    // of it up to the last page that went back (in handle pages).
    static constexpr std::size_t flat_small_page_bytes = std::size_t{2} << 20;
    static constexpr std::size_t flat_first_stretch = flat_small_page_bytes / (page_size * sizeof(Entry*));
    std::size_t flat_small_until_ = flat_first_stretch;
    bool flat_returns_ = false;
    Entry** flat_ = nullptr;
    // The largest flat_limit ever published: no entry at or above it was written.
    std::uint64_t flat_high_ = 0;
    bool flat_tried_ = false;
    // The published record of pages_ (handle_table()), rewritten whenever
    // pages_ is resized.
    HandleTable handle_table_{nullptr, 0, nullptr, 0};
    // The indices of the pages that exist, ascending, so that the walks in
    // handle order (sweep, for_each, next_live) skip released pages. A page
    // is appended when its first handle is reserved, which is above every
    // page before it. The index of a page that free() releases stays until
    // a sweep or compact_pages() removes it; released_pages_ counts those.
    std::vector<std::size_t> live_pages_;
    std::size_t released_pages_ = 0;
    std::size_t swept_pages_ = 0;
    std::uint64_t last_identity_ = 0;
    std::uint64_t prefetch_handle_limit_ = 0;
    std::size_t prefetch_ahead_ = 3;
    std::uint64_t storage_revision_ = 0;
    bool track_gc_writes_ = false;
    // Some array was widened: its elements are in a block that only its
    // entry names.
    bool widened_array_ = false;
    std::unique_ptr<Entry*[]> old_log_ = std::make_unique<Entry*[]>(old_log_capacity);
    OldWrites old_writes_{0, 0, old_log_.get(), old_log_.get() + old_log_capacity};
    bool old_free_is_write_ = true;
    bool keeps_marks_ = false;
    TextCounters text_counters_{};
#ifndef NEURA_WASM_RUNTIME
    std::unique_ptr<detail::SweepReclaimer> sweep_reclaimer_;
    bool reclaimer_unavailable_ = false;
#endif
};

#ifndef NEURA_WASM_RUNTIME
// One exclusive handoff. After publication the old pages contain only
// unreachable entries. Chunks remain owned by Heap and outlive this job.
// No worker follows a guest edge, consults a live page, or writes a link
// visible to the allocator. Only the owner splices completed chains.
class Heap::SweepBatch {
public:
    SweepBatch() = default;
    SweepBatch(const SweepBatch&) = delete;
    SweepBatch& operator=(const SweepBatch&) = delete;
    std::size_t pages() const noexcept { return count_; }
    std::size_t handles() const noexcept { return handles_; }
    std::uint64_t cells() const noexcept { return cells_; }

    void sweep() noexcept {
        const auto recycle = [&](void* block, std::size_t bytes) {
            if (!bytes) return;
            if (!Blocks::pooled || bytes > Blocks::largest) std::free(block);
            else runs_.add(block);
        };
        for (std::size_t i = 0; i < count_; ++i) {
            auto* page = pages_[i];
            for (auto* item : *page) {
                if (item) dispose(item, recycle);
            }
            delete page;
        }
        count_ = handles_ = bytes_ = cells_ = 0;
    }

    // A detached batch always publishes completed free chains to the
    // owner. Leave its active bump range alone, including on fallback.
    // The runs stay as the worker wrote them: joining them would lengthen
    // the owner's pause.
    void merge(Heap& heap) noexcept { runs_.flush(heap.blocks_.native, false, false); }

private:
    friend class Heap;
    static constexpr std::size_t limit = 2 * 1024 * 1024;
    // The entries of one page that are given up, by their place in it.
    using Dead = std::array<Entry*, page_size>;
    std::array<Dead*, 128> pages_{};
    Blocks::FreeRuns runs_;
    std::size_t count_ = 0, handles_ = 0, bytes_ = 0;
    std::uint64_t cells_ = 0;

    bool admit(const Page& page) const noexcept {
        // Include header, rounding, initialized mask and both buffers of
        // widened arrays. Lists and large or unaccounted rows are ineligible.
        return count_ < pages_.size() && page.fixed() &&
            sizeof(Dead) + 32 * page.live() + 32 * page.cells() <= limit - bytes_;
    }
};

inline std::uint64_t Heap::sweep_pages(SweepBatch& batch) noexcept {
    std::uint64_t credited = 0;
    std::size_t kept = 0;
    swept_pages_ = 0;
    DeadFlatRun dead_flat{this};
    for (const auto page : live_pages_) {
        auto& slot = pages_[page];
        auto* old = slot;
        if (!old) continue;
        if (page > (last_handle() >> page_bits)) {
            live_pages_[kept++] = page;
            continue;
        }
        ++swept_pages_;
        std::size_t survivors = 0;
        for (auto word : old->marks) survivors += std::popcount(word);
        const bool sealed = page < ((last_handle() + 1) >> page_bits);
        SweepBatch::Dead* dead = nullptr;
        if (survivors == old->live()) {
            old->marks.fill(0);
        } else if (survivors * 4 <= old->live() && batch.admit(*old) && (dead = new (std::nothrow) SweepBatch::Dead{})) {
            // Hand the dead entries over and clear their slots here. The
            // sparse survivors stay where they are.
            for (std::size_t i = 0; i < page_size; ++i) {
                auto*& item = old->entries[i];
                if (!item || (old->marks[i / 64] & (std::uint64_t{1} << (i % 64)))) continue;
                (*dead)[i] = std::exchange(item, nullptr);
            }
            std::uint64_t kept_charge = 0;
            for (std::size_t i = 0; survivors != 0 && i < page_size; ++i) {
                if (const auto* item = old->entries[i]) kept_charge += page_charge(1 + item->count);
            }
            old->marks.fill(0);
            const auto dead_cells = (old->charge - kept_charge) & ((1u << 20) - 1);
            const auto dead_handles = old->live() - survivors;
            old->charge = kept_charge;
            old->counts -= dead_handles + (dead_cells << 16);
            credited += dead_cells;
            batch.cells_ += dead_cells;
            batch.handles_ += dead_handles;
            batch.bytes_ += sizeof(SweepBatch::Dead) + 32 * dead_handles + 32 * dead_cells;
            batch.pages_[batch.count_++] = dead;
        } else {
            // Mixed high-density pages, mutable lengths, cap overflow or
            // replacement allocation failure. Use exactly the same marks.
            for (std::size_t i = 0; i < page_size; ++i) {
                auto*& item = old->entries[i];
                if (!item || (old->marks[i / 64] & (std::uint64_t{1} << (i % 64)))) continue;
                credited += 1 + item->count;
                old->forget(item);
                old->leave(item);
                release(std::exchange(item, nullptr));
            }
            old->marks.fill(0);
        }
        if (!old->live() && sealed) {
            recycle_page(std::exchange(slot, nullptr));
            dead_flat.note(page);
        } else {
            live_pages_[kept++] = page;
        }
    }
    dead_flat.flush();
    live_pages_.resize(kept);
    released_pages_ = 0;
    return credited;
}
#endif

static_assert(Heap::kind_offset() == 0 && Heap::flags_offset() == 1 && Heap::declared_width_offset() == 2 &&
              Heap::storage_width_offset() == 3 && Heap::type_offset() == 4 && Heap::count_offset() == 8);
static_assert(Heap::marked_flag_mask() == 1 && Heap::inline_flag_mask() == 2);
static_assert(Heap::header_flags_offset() == 2 && Heap::header_bits == 16 && Heap::identity_offset() == 16);
static_assert(Heap::initialized_offset() == 24 && Heap::first_field_offset(0) == 24 &&
              Heap::first_field_offset(16) == 24 && Heap::first_field_offset(17) == 32 &&
              Heap::first_field_offset(80) == 32 && Heap::first_field_offset(81) == 40);
static_assert(Heap::handle_page_bits() == 8 && Heap::handle_page_mask() == 255 && Heap::page_entries_offset() == 0);
static_assert(Heap::page_counts_offset() == 8);
#ifndef NEURA_WASM_RUNTIME
static_assert(offsetof(Heap::HandleTable, pages) == 0 && offsetof(Heap::HandleTable, count) == 8);
static_assert(offsetof(Heap::NativeAllocator, free) == 0 && offsetof(Heap::NativeAllocator, next) == 8 * 37 &&
              offsetof(Heap::NativeAllocator, end) == 16 * 37 && offsetof(Heap::NativeAllocator, last) == 24 * 37);
#endif
static_assert(Heap::length_offset() == 8 && Heap::data_offset() == 16 && Heap::inline_data_offset() == 24 &&
              Heap::list_capacity_offset() == 24 && Heap::list_version_offset() == 32);

// An entry being built outside the heap: the result of an operation that
// computes its contents before it allocates (text building, host values,
// imported graphs, kernel results, launch arguments). It is not live and has
// no handle; Heap::create() copies it into a new entry. While it is built, a
// collection can run; the executor roots the references the builder already
// holds (through references() or visit_references()). Building never touches
// the heap.
class Heap::Builder {
public:
    // An object of `fields` fields, none initialized.
    static Builder object(std::uint32_t layout, std::size_t fields) {
        Builder b;
        b.kind_ = EntryKind::Object;
        b.type_ = layout;
        b.cells_.assign(fields, 0);
        b.initialized_.assign(fields, 0);
        return b;
    }

    // An empty array or list.
    static Builder collection(EntryKind kind, std::uint32_t type, ElementWidth width) {
        Builder b;
        b.kind_ = kind;
        b.type_ = type;
        b.width_ = width;
        return b;
    }

    // An empty text or bytes entry.
    static Builder text(EntryKind kind, std::uint32_t type) {
        Builder b;
        b.kind_ = kind;
        b.type_ = type;
        b.width_ = ElementWidth::W1;
        return b;
    }

    // A text or bytes entry of the low byte of every element of array or
    // list `source` of `heap`, to which nothing is appended. The bytes of a
    // large one are written into the block its entry will use, so that
    // Heap::create() copies nothing.
    static Builder text_of_elements(EntryKind kind, std::uint32_t type, const Heap& heap, Ref source) {
        auto b = text(kind, type);
        const auto view = heap.elements(source);
        if (view.width == ElementWidth::W1) {
            const auto bytes = inline_bytes(view.length, ElementWidth::W1);
            if (Blocks::unpooled(bytes)) {
                b.block_.reset(static_cast<unsigned char*>(detail::allocate_unpooled(bytes)));
                b.block_length_ = view.length;
                if (view.length != 0) std::memcpy(b.block_.get() + sizeof(ArrayEntry), view.data, view.length);
                return b;
            }
        }
        b.append_elements(heap, source);
        return b;
    }

    EntryKind kind() const { return kind_; }
    std::uint32_t type() const { return type_; }

    // The cells the entry will count for (Heap::cells()).
    std::uint64_t cells() const { return 1 + cells_.size() + size(); }

    // Objects: stores a field and marks it initialized.
    void set_field(std::uint32_t field, std::uint64_t bits) {
        cells_[field] = bits;
        initialized_[field] = 1;
    }

    // Arrays and lists.
    std::size_t length() const { return cells_.size(); }
    void reserve(std::size_t length) { cells_.reserve(length); }
    void push(std::uint64_t bits) { cells_.push_back(bits); }
    // One element per byte of `bytes`, zero-extended.
    void push_bytes(const unsigned char* bytes, std::size_t count) { cells_.insert(cells_.end(), bytes, bytes + count); }
    // The elements so far of a collection whose elements are references, as
    // temporary roots for a collection that runs while it is built. Valid
    // until the builder changes.
    std::span<const std::uint64_t> references() const { return cells_; }

    // Text and bytes.
    std::size_t size() const { return block_ ? block_length_ : bytes_.size(); }
    void reserve_bytes(std::size_t bytes) { bytes_.reserve(bytes); }
    void append(std::string_view bytes) { bytes_.append(bytes); }
    void push_byte(unsigned char byte) { bytes_.push_back(static_cast<char>(byte)); }
    // The low byte of every element of array or list `source` of `heap`.
    void append_elements(const Heap& heap, Ref source) {
        const auto view = heap.elements(source);
        const auto count = view.length;
        if (count == 0) return;
        const auto end = detail::add_elements(bytes_.size(), count, bytes_.max_size());
        if (view.width == ElementWidth::W1) {
            bytes_.append(reinterpret_cast<const char*>(view.data), count);
            return;
        }
        bytes_.reserve(end);
        for (std::size_t i = 0; i < count; ++i) {
            bytes_.push_back(static_cast<char>(static_cast<unsigned char>(heap.element(source, i))));
        }
    }
    // Empties the bytes and releases their storage.
    void clear_bytes() {
        std::string{}.swap(bytes_);
        block_.reset();
    }
    // The bytes so far, valid until the builder changes.
    std::string_view bytes() const {
        if (block_) return {reinterpret_cast<const char*>(block_.get()) + sizeof(ArrayEntry), block_length_};
        return bytes_;
    }

    // As Heap::visit_fields() and Heap::visit_elements(), for the entry
    // being built: what a collection marks through the allocation in flight.
    template <typename Visit>
    void visit_fields(std::span<const std::size_t> positions, Visit&& visit) const {
        for (const auto field : positions) {
            if (initialized_[field]) visit(cells_[field]);
        }
    }
    template <typename Visit>
    void visit_elements(Visit&& visit) const {
        for (const auto bits : cells_) visit(bits);
    }
    // As visit_fields() and visit_elements(), last to first.
    template <typename Visit>
    void visit_fields_reverse(std::span<const std::size_t> positions, Visit&& visit) const {
        for (auto at = positions.size(); at-- > 0;) {
            const auto field = positions[at];
            if (initialized_[field]) visit(cells_[field]);
        }
    }
    template <typename Visit>
    void visit_elements_reverse(Visit&& visit) const {
        for (auto at = cells_.size(); at-- > 0;) visit(cells_[at]);
    }
    // As Heap::visit_components_reverse(), for the collection being built.
    template <typename Visit>
    void visit_components_reverse(std::size_t stride, std::span<const std::size_t> positions, Visit&& visit) const {
        for (auto element = cells_.size() / stride; element-- > 0;) {
            for (auto at = positions.size(); at-- > 0;) visit(cells_[element * stride + positions[at]]);
        }
    }

private:
    friend class Heap;
    EntryKind kind_ = EntryKind::Object;
    // The declared element width (Heap::declared_width()).
    ElementWidth width_ = ElementWidth::W8;
    std::uint32_t type_ = 0;
    std::vector<std::uint64_t> cells_;
    std::vector<std::uint8_t> initialized_;
    std::string bytes_;
    // The block of the entry of text_of_elements(), if it is made already:
    // its bytes are in place, its header is not written.
    struct FreeBlock {
        void operator()(unsigned char* block) const { std::free(block); }
    };
    std::unique_ptr<unsigned char, FreeBlock> block_;
    std::size_t block_length_ = 0;
};

inline std::uint64_t Heap::create(Builder&& built) {
    switch (built.kind_) {
    case EntryKind::Object: {
        reserve_handle();
        auto* item = new_object(built.type_, built.cells_.size());
        auto* fields = field_words(*item);
        for (std::size_t i = 0; i < built.cells_.size(); ++i) {
            fields[i] = built.cells_[i];
            if (built.initialized_[i] != 0) set_field_flag(*item, i);
        }
        return store_new(&item->head);
    }
    case EntryKind::Array:
    case EntryKind::List:
        return create_collection(built.kind_, built.type_, built.width_, built.cells_);
    case EntryKind::Text:
    case EntryKind::Bytes:
        break;
    }
    if (built.block_) {
        reserve_handle();
        const auto length = built.block_length_;
        blocks_.note_unpooled(inline_bytes(length, ElementWidth::W1));
        auto* item = new (built.block_.release()) ArrayEntry{};
        item->head = {built.kind_, inline_flag, {{ElementWidth::W1, ElementWidth::W1}}, built.type_, length};
        item->data = reinterpret_cast<unsigned char*>(item + 1);
        ++text_counters_.allocations;
        text_counters_.bytes_copied += length;
        return store_new(&item->head);
    }
    return create_text(built.kind_, built.type_, built.bytes_);
}

} // namespace neura::nvm
