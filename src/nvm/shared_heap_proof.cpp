#include "shared_heap_proof.hpp"

#include <array>
#include <limits>
#include <stdexcept>
#include <utility>

namespace neura::nvm {
namespace {

std::size_t scratch_size(std::size_t max_handles) {
    if (max_handles == 0 || max_handles == std::numeric_limits<std::size_t>::max())
        throw std::invalid_argument("invalid shared heap proof handle capacity");
    return max_handles + 1; // Reserve index zero for nil.
}

bool strong_type(nvr::TypeKind kind) {
    return kind == nvr::TypeKind::Object || kind == nvr::TypeKind::Array || kind == nvr::TypeKind::List;
}

nvr::Image fixture_schema() {
    nvr::Image schema;
    schema.types = {{nvr::TypeKind::Unsigned, 64, 0}, {nvr::TypeKind::Object, 0, 0}};
    schema.layouts = {{nvr::absent, {0, 1}, {}}};
    return schema;
}

void validate_schema(const std::vector<nvr::Type>& types, const std::vector<nvr::Layout>& layouts) {
    if (types.empty() || types.size() > 1024 || layouts.size() > 1024)
        throw std::invalid_argument("unsupported shared heap schema size");
    for (const auto& type : types) {
        switch (type.kind) {
        case nvr::TypeKind::Signed:
        case nvr::TypeKind::Unsigned:
            if (type.width != 64 || type.reference != 0)
                throw std::invalid_argument("shared heap schema supports canonical 64-bit integer cells");
            break;
        case nvr::TypeKind::Object:
            if (type.width != 0 || type.reference >= layouts.size())
                throw std::invalid_argument("invalid exact object layout");
            break;
        case nvr::TypeKind::Array:
        case nvr::TypeKind::List:
            if (type.width != 0 || type.reference >= types.size())
                throw std::invalid_argument("invalid shared heap element type");
            break;
        default:
            throw std::invalid_argument("unsupported shared heap cell kind");
        }
    }
    for (const auto& layout : layouts) {
        if (layout.parent != nvr::absent || !layout.interfaces.empty() || layout.fields.size() > 1024 ||
            std::ranges::any_of(layout.fields, [&](auto field) { return field >= types.size(); }))
            throw std::invalid_argument("shared heap requires bounded exact object layouts");
    }
}

const std::vector<nvr::Type>& validated_types(const nvr::Image& schema) {
    // Reject oversized or unsupported schema input before copying its tables.
    validate_schema(schema.types, schema.layouts);
    return schema.types;
}

} // namespace

SharedHeapProof::SharedHeapProof(std::size_t workers, std::size_t max_tasks,
                                 std::size_t root_capacity, std::size_t max_handles)
    : SharedHeapProof(fixture_schema(), workers, max_tasks, root_capacity, max_handles) {}

SharedHeapProof::SharedHeapProof(const nvr::Image& schema, std::size_t workers, std::size_t max_tasks,
                                 std::size_t root_capacity, std::size_t max_handles)
    : types_(validated_types(schema)), layouts_(schema.layouts), roots_(workers, root_capacity, max_tasks),
      root_capacity_(root_capacity), task_roots_(max_tasks), seen_(scratch_size(max_handles)),
      owners_(seen_.size()), publications_(max_tasks) {
    if (max_tasks == 0) throw std::invalid_argument("shared heap proof requires task capacity");
    work_.reserve(max_handles);
    published_.reserve(max_tasks);
    for (auto& roots : task_roots_) roots.reserve(root_capacity);
}

SharedHeapProof::Mutator::Mutator(SharedHeapProof& owner, std::size_t worker, Key key)
    : owner_(&owner), worker_(worker), key_(key), thread_(std::this_thread::get_id()) {}

SharedHeapProof::Mutator::Mutator(Mutator&& other) noexcept
    : owner_(std::exchange(other.owner_, nullptr)), worker_(other.worker_),
      key_(other.key_), thread_(other.thread_) {}

SharedHeapProof::Mutator::~Mutator() {
    if (owner_) live().close(*this);
}

SharedHeapProof& SharedHeapProof::Mutator::live() const {
    if (!owner_ || thread_ != std::this_thread::get_id())
        throw std::logic_error("invalid shared heap mutator owner");
    return *owner_;
}

std::optional<SharedHeapProof::Mutator> SharedHeapProof::start(std::size_t worker) {
    if (!roots_.enter(worker)) return std::nullopt;
    const auto key = roots_.bind_task(worker);
    if (!key) {
        roots_.finish(worker);
        return std::nullopt;
    }
    return Mutator(*this, worker, *key);
}

std::optional<SharedHeapProof::Mutator> SharedHeapProof::resume(std::size_t worker, Continuation key) {
    if (!roots_.claim_task(worker, key)) return std::nullopt;
    // This constrained proof stores its whole owned root set in a stable
    // task slot, so there are no frame/register moves before confirmation.
    // A VM caller must restore those frames before retiring the parked copy.
    roots_.confirm_claim(worker, key);
    return Mutator(*this, worker, key.task);
}

std::vector<ManagedRoot>& SharedHeapProof::roots_for(Key key) {
    return task_roots_[key.slot];
}

Heap::Ref SharedHeapProof::resolve_locked(Key owner, Object object) {
    if (owner != object.key_)
        throw std::logic_error("object does not belong to this shared heap task");
    const auto& roots = roots_for(owner);
    if (std::ranges::find(roots, object.id_, &ManagedRoot::handle) == roots.end())
        throw std::logic_error("object is not a live application root");
    const auto ref = heap_.find(object.id_);
    if (!ref) throw std::logic_error("shared heap lost a rooted object");
    return ref;
}

std::optional<SharedHeapProof::Object> SharedHeapProof::add_root(Key owner, std::uint64_t handle) {
    auto& roots = roots_for(owner);
    if (std::ranges::find(roots, handle, &ManagedRoot::handle) != roots.end()) return Object(owner, handle);
    if (roots.size() == root_capacity_) return std::nullopt;
    const auto ref = heap_.find(handle);
    if (!ref || handle >= owners_.size() || (!owners_[handle].frozen && owners_[handle].task != owner))
        throw std::logic_error("invalid shared heap root ownership");
    roots.push_back({handle, heap_.type(ref), heap_.kind(ref)});
    return Object(owner, handle);
}

std::uint32_t SharedHeapProof::cell_type(Heap::Ref ref, std::size_t index) const {
    if (heap_.kind(ref) == EntryKind::Object) return layouts_.at(heap_.type(ref)).fields.at(index);
    if (index >= heap_.length(ref)) throw std::out_of_range("shared heap element index");
    return types_.at(heap_.type(ref)).reference;
}

bool SharedHeapProof::matches_type(std::uint64_t handle, std::uint32_t id) const {
    const auto& type = types_.at(id);
    switch (type.kind) {
    case nvr::TypeKind::Object: return ManagedRoot{handle, type.reference, EntryKind::Object}.matches_live(heap_);
    case nvr::TypeKind::Array: return ManagedRoot{handle, id, EntryKind::Array}.matches_live(heap_);
    case nvr::TypeKind::List: return ManagedRoot{handle, id, EntryKind::List}.matches_live(heap_);
    default: return false;
    }
}

void SharedHeapProof::check_write(Key owner, Object object) {
    (void)resolve_locked(owner, object);
    if (owners_[object.id_].frozen || owners_[object.id_].task != owner)
        throw std::logic_error("shared heap write requires a mutable owned cell");
}

std::optional<SharedHeapProof::Object> SharedHeapProof::Mutator::allocate(std::uint64_t scalar) {
    auto& world = live();
    // Compatibility fixture helper only. Reject before allocation if this
    // image doesn't provide the simple scalar field at position zero.
    if (world.layouts_.empty() || world.layouts_[layout].fields.empty() ||
        strong_type(world.types_[world.layouts_[layout].fields[scalar_field]].kind))
        throw std::invalid_argument("shared heap fixture layout has no scalar field");
    auto result = object(layout);
    if (result) put_scalar(*result, scalar_field, scalar);
    return result;
}

std::optional<SharedHeapProof::Object> SharedHeapProof::Mutator::object(std::uint32_t logical_layout) {
    auto& world = live();
    std::lock_guard lock(world.heap_mutex_);
    const auto fields = world.layouts_.at(logical_layout).fields.size();
    if (world.roots_for(key_).size() == world.root_capacity_ ||
        world.heap_.last_handle() >= world.seen_.size() - 1) return std::nullopt;
    const auto handle = world.heap_.create_object(logical_layout, fields);
    world.owners_[handle].task = key_;
    return world.add_root(key_, handle);
}

std::optional<SharedHeapProof::Object> SharedHeapProof::Mutator::collection(std::uint32_t type, std::size_t length) {
    auto& world = live();
    std::lock_guard lock(world.heap_mutex_);
    const auto kind = world.types_.at(type).kind;
    if (kind != nvr::TypeKind::Array && kind != nvr::TypeKind::List)
        throw std::invalid_argument("expected shared heap array or list type");
    if (length > max_collection_length || world.roots_for(key_).size() == world.root_capacity_ ||
        world.heap_.last_handle() >= world.seen_.size() - 1) return std::nullopt;
    const auto handle = world.heap_.create_filled(
        kind == nvr::TypeKind::Array ? EntryKind::Array : EntryKind::List,
        type, ElementWidth::W8, length, 0);
    world.owners_[handle].task = key_;
    return world.add_root(key_, handle);
}

void SharedHeapProof::Mutator::put_scalar(Object object, std::size_t index, std::uint64_t scalar) {
    auto& world = live();
    std::lock_guard lock(world.heap_mutex_);
    world.check_write(key_, object);
    const auto ref = world.resolve_locked(key_, object);
    if (strong_type(world.types_[world.cell_type(ref, index)].kind))
        throw std::invalid_argument("cannot store scalar in shared heap reference cell");
    if (world.heap_.kind(ref) == EntryKind::Object) world.heap_.set_field(ref, static_cast<std::uint32_t>(index), scalar);
    else world.heap_.set_element(ref, index, scalar);
}

void SharedHeapProof::Mutator::put_child(Object parent, std::size_t index, Object child) {
    auto& world = live();
    std::lock_guard lock(world.heap_mutex_);
    world.check_write(key_, parent);
    const auto target = world.resolve_locked(key_, parent);
    (void)world.resolve_locked(key_, child);
    if (!world.matches_type(child.id_, world.cell_type(target, index)))
        throw std::invalid_argument("incompatible exact shared heap reference type");
    if (world.heap_.kind(target) == EntryKind::Object)
        world.heap_.set_field(target, static_cast<std::uint32_t>(index), child.id_);
    else world.heap_.set_element(target, index, child.id_);
}

std::uint64_t SharedHeapProof::Mutator::get_scalar(Object object, std::size_t index) {
    auto& world = live();
    std::lock_guard lock(world.heap_mutex_);
    const auto ref = world.resolve_locked(key_, object);
    if (strong_type(world.types_[world.cell_type(ref, index)].kind))
        throw std::invalid_argument("cannot read shared heap reference as scalar");
    if (world.heap_.kind(ref) != EntryKind::Object) return world.heap_.element(ref, index);
    if (!world.heap_.initialized(ref, static_cast<std::uint32_t>(index)))
        throw std::logic_error("shared heap scalar field not initialized");
    return world.heap_.field(ref, static_cast<std::uint32_t>(index));
}

std::optional<SharedHeapProof::Object> SharedHeapProof::Mutator::root_child(Object parent, std::size_t index) {
    auto& world = live();
    std::lock_guard lock(world.heap_mutex_);
    const auto target = world.resolve_locked(key_, parent);
    const auto type = world.cell_type(target, index);
    if (!strong_type(world.types_[type].kind))
        throw std::invalid_argument("cannot read shared heap scalar as reference");
    std::uint64_t handle = 0;
    if (world.heap_.kind(target) == EntryKind::Object) {
        const std::array<std::size_t, 1> position = {index};
        world.heap_.visit_fields(target, position, [&](auto child) { handle = child; });
    } else handle = world.heap_.element(target, index);
    if (handle == 0) return std::nullopt;
    if (!world.matches_type(handle, type)) throw std::logic_error("shared heap lost a typed child");
    return world.add_root(key_, handle);
}

void SharedHeapProof::Mutator::set_scalar(Object object, std::uint64_t scalar) {
    put_scalar(object, scalar_field, scalar);
}

void SharedHeapProof::Mutator::set_child(Object parent, Object child) {
    put_child(parent, child_field, child);
}

std::uint64_t SharedHeapProof::Mutator::scalar(Object object) {
    return get_scalar(object, scalar_field);
}

std::optional<std::uint64_t> SharedHeapProof::Mutator::child_scalar(Object parent) {
    auto& world = live();
    std::lock_guard lock(world.heap_mutex_);
    const auto target = world.resolve_locked(key_, parent);
    const auto type = world.cell_type(target, child_field);
    if (!strong_type(world.types_[type].kind) || world.heap_.kind(target) != EntryKind::Object)
        throw std::invalid_argument("invalid shared heap fixture child layout");
    std::optional<std::uint64_t> scalar;
    const std::array<std::size_t, 1> reference_slots = {child_field};
    world.heap_.visit_fields(target, reference_slots, [&](std::uint64_t handle) {
        if (handle == 0) return;
        if (!world.matches_type(handle, type)) throw std::logic_error("shared heap lost a typed child");
        const auto child = world.heap_.find(handle);
        const auto scalar_type = world.cell_type(child, scalar_field);
        if (strong_type(world.types_[scalar_type].kind) || world.heap_.kind(child) != EntryKind::Object ||
            !world.heap_.initialized(child, scalar_field)) throw std::logic_error("not a fixture scalar field");
        scalar = world.heap_.field(child, scalar_field);
    });
    return scalar;
}

void SharedHeapProof::Mutator::drop(Object object) {
    auto& world = live();
    std::lock_guard lock(world.heap_mutex_);
    (void)world.resolve_locked(key_, object);
    std::erase_if(world.roots_for(key_), [&](const auto& root) { return root.handle == object.id_; });
}

bool SharedHeapProof::Mutator::poll() {
    auto& world = live();
    // Only this worker owns the task buffer until the handshake returns.
    // The collector reads copies, not this vector. No Heap lock here.
    const auto result = world.roots_.poll(worker_, world.roots_for(key_));
    if (result == RendezvousRoots::Poll::Stopped) {
        world.roots_for(key_).clear();
        owner_ = nullptr;
        return false;
    }
    if (result != RendezvousRoots::Poll::Continue)
        throw std::logic_error("shared heap proof root publication failed");
    return true;
}

std::optional<SharedHeapProof::Continuation> SharedHeapProof::Mutator::park() {
    auto& world = live();
    const auto parked = world.roots_.park_task(worker_, key_, world.roots_for(key_));
    if (parked) owner_ = nullptr;
    return parked;
}

void SharedHeapProof::close(Mutator& mutator) {
    roots_for(mutator.key_).clear();
    roots_.finish(mutator.worker_);
    mutator.owner_ = nullptr;
}

bool SharedHeapProof::build_closure(std::span<const ManagedRoot> roots, std::span<const ManagedRoot> global) {
    work_.clear();
    std::ranges::fill(seen_, 0);
    bool valid = true;
    const auto push = [&](std::uint64_t handle) {
        if (handle == 0 || handle >= seen_.size()) {
            valid = false;
        } else if (!std::exchange(seen_[handle], 1)) {
            work_.push_back(handle);
        }
    };
    for (const auto& root : roots) {
        if (!root.matches_live(heap_)) return false;
        push(root.handle);
    }
    for (const auto& root : global) {
        if (!root.matches_live(heap_) || root.handle >= owners_.size() || !owners_[root.handle].frozen)
            return false;
        push(root.handle);
    }
    for (std::size_t i = 0; valid && i < work_.size(); ++i) {
        const auto handle = work_[i];
        const auto ref = heap_.find(handle);
        const auto kind = heap_.kind(ref);
        const auto type = heap_.type(ref);
        const auto edge = [&](std::uint64_t child, std::uint32_t expected) {
            if (child == 0 || !valid) return;
            if (child >= owners_.size() || !matches_type(child, expected)) {
                valid = false;
                return;
            }
            const auto& parent = owners_[handle];
            const auto& target = owners_[child];
            // A frozen graph cannot point back to mutable storage. Mutable
            // graphs may point only at owned mutable or frozen cells.
            if (!target.frozen && (parent.frozen || parent.task != target.task)) {
                valid = false;
                return;
            }
            push(child);
        };
        if (kind == EntryKind::Object) {
            if (type >= layouts_.size() || layouts_[type].fields.size() != heap_.field_count(ref))
                return false;
            const auto& fields = layouts_[type].fields;
            for (std::size_t pos = 0; pos < fields.size(); ++pos) {
                if (!strong_type(types_[fields[pos]].kind)) continue;
                const std::array<std::size_t, 1> position = {pos};
                heap_.visit_fields(ref, position, [&](std::uint64_t child) { edge(child, fields[pos]); });
            }
        } else if (kind == EntryKind::Array || kind == EntryKind::List) {
            const auto expected_kind = kind == EntryKind::Array ? nvr::TypeKind::Array : nvr::TypeKind::List;
            if (type >= types_.size() || types_[type].kind != expected_kind) return false;
            const auto element = types_[type].reference;
            if (strong_type(types_[element].kind))
                heap_.visit_elements(ref, [&](std::uint64_t child) { edge(child, element); });
        } else return false;
    }
    return valid;
}

std::optional<SharedHeapProof::Publication> SharedHeapProof::freeze(Key owner, Object object) {
    const auto ref = resolve_locked(owner, object);
    auto slot = std::ranges::find(publications_, std::uint64_t{0}, &Posted::id);
    if (slot == publications_.end() || publication_id_ == std::numeric_limits<std::uint64_t>::max())
        return std::nullopt;
    const ManagedRoot root{object.id_, heap_.type(ref), heap_.kind(ref)};
    if (!build_closure(std::span(&root, 1), {}))
        throw std::logic_error("invalid typed shared heap graph");
    for (const auto handle : work_) {
        if (!owners_[handle].frozen && owners_[handle].task != owner)
            throw std::logic_error("cannot publish another task's mutable graph");
    }
    // Complete closure and reserved ticket before mutation. Everything below
    // is nonthrowing under the lock; no partial freeze or orphan publication.
    for (const auto handle : work_) owners_[handle].frozen = true;
    *slot = {++publication_id_, root};
    return Publication(owner.run, slot->id);
}

SharedHeapProof::Posted* SharedHeapProof::posted(Key owner, Publication publication) {
    if (owner.run != publication.run_) return nullptr;
    const auto slot = std::ranges::find(publications_, publication.sequence_, &Posted::id);
    return slot == publications_.end() ? nullptr : &*slot;
}

std::optional<SharedHeapProof::Publication> SharedHeapProof::Mutator::publish(Object object) {
    auto& world = live();
    std::lock_guard lock(world.heap_mutex_);
    return world.freeze(key_, object);
}

std::optional<SharedHeapProof::Object> SharedHeapProof::Mutator::import(Publication publication) {
    auto& world = live();
    std::lock_guard lock(world.heap_mutex_);
    if (const auto* cell = world.posted(key_, publication))
        return world.add_root(key_, cell->root.handle);
    return std::nullopt;
}

bool SharedHeapProof::Mutator::revoke(Publication publication) {
    auto& world = live();
    std::lock_guard lock(world.heap_mutex_);
    if (auto* cell = world.posted(key_, publication)) {
        cell->id = 0;
        return true;
    }
    return false;
}

SharedHeapProof::Collection SharedHeapProof::collect(Epoch epoch) {
    std::size_t reclaimed = 0;
    bool valid_graph = true;
    const auto result = roots_.collect(epoch, heap_, [&] {
        // The collector lease already excludes writes before root validation.
        published_.clear();
        for (const auto& slot : publications_) if (slot.id != 0) published_.push_back(slot.root);
        return std::span<const ManagedRoot>(published_);
    }, [&](Heap& heap, std::span<const ManagedRoot> published, std::span<const ManagedRoot> global) {
        std::lock_guard lock(heap_mutex_);
        valid_graph = build_closure(published, global);
        if (!valid_graph) return;
        for (const auto handle : work_) heap.mark(handle, heap.find(handle));
        heap.sweep([&](auto, auto) { ++reclaimed; });
    });
    return {valid_graph ? result : RendezvousRoots::Collect::InvalidRoot, reclaimed};
}

} // namespace neura::nvm
