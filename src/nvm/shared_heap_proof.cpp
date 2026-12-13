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

} // namespace

SharedHeapProof::SharedHeapProof(std::size_t workers, std::size_t max_tasks,
                                 std::size_t root_capacity, std::size_t max_handles)
    : roots_(workers, root_capacity, max_tasks), root_capacity_(root_capacity),
      task_roots_(max_tasks), seen_(scratch_size(max_handles)) {
    if (max_tasks == 0) throw std::invalid_argument("shared heap proof requires task capacity");
    work_.reserve(max_handles);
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

std::optional<SharedHeapProof::Object> SharedHeapProof::Mutator::allocate(std::uint64_t scalar) {
    auto& world = live();
    std::lock_guard lock(world.heap_mutex_);
    auto& roots = world.roots_for(key_);
    if (roots.size() == world.root_capacity_ || world.heap_.last_handle() >= world.seen_.size() - 1)
        return std::nullopt;
    const auto handle = world.heap_.create_object(layout, 2);
    world.heap_.set_field(world.heap_.find(handle), scalar_field, scalar);
    roots.push_back({handle, layout, EntryKind::Object});
    return Object(key_, handle);
}

void SharedHeapProof::Mutator::set_scalar(Object object, std::uint64_t scalar) {
    auto& world = live();
    std::lock_guard lock(world.heap_mutex_);
    world.heap_.set_field(world.resolve_locked(key_, object), scalar_field, scalar);
}

void SharedHeapProof::Mutator::set_child(Object parent, Object child) {
    auto& world = live();
    std::lock_guard lock(world.heap_mutex_);
    const auto target = world.resolve_locked(key_, parent);
    (void)world.resolve_locked(key_, child);
    world.heap_.set_field(target, child_field, child.id_);
}

std::uint64_t SharedHeapProof::Mutator::scalar(Object object) {
    auto& world = live();
    std::lock_guard lock(world.heap_mutex_);
    return world.heap_.field(world.resolve_locked(key_, object), scalar_field);
}

std::optional<std::uint64_t> SharedHeapProof::Mutator::child_scalar(Object parent) {
    auto& world = live();
    std::lock_guard lock(world.heap_mutex_);
    const auto target = world.resolve_locked(key_, parent);
    std::optional<std::uint64_t> scalar;
    const std::array<std::size_t, 1> reference_slots = {child_field};
    world.heap_.visit_fields(target, reference_slots, [&](std::uint64_t handle) {
        if (handle == 0) return;
        const auto child = world.heap_.find(handle);
        if (!child) throw std::logic_error("shared heap lost a reachable child");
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

SharedHeapProof::Collection SharedHeapProof::collect(Epoch epoch) {
    std::size_t reclaimed = 0;
    bool valid_graph = true;
    const auto result = roots_.collect(epoch, heap_, [] { return std::span<const ManagedRoot>{}; },
        [&](Heap& heap, std::span<const ManagedRoot> published, std::span<const ManagedRoot>) {
            // All mutators acknowledged before validation and this lock.
            // A complete verified closure is established before setting any
            // marks; invalid child metadata can never cause a partial sweep.
            std::lock_guard lock(heap_mutex_);
            work_.clear();
            std::ranges::fill(seen_, 0);
            const auto enqueue = [&](std::uint64_t handle) {
                if (handle == 0 || !valid_graph) return;
                if (handle >= seen_.size() || !ManagedRoot{handle, layout, EntryKind::Object}.matches_live(heap)) {
                    valid_graph = false;
                } else if (!std::exchange(seen_[handle], 1)) {
                    work_.push_back(handle);
                }
            };
            for (const auto& root : published) enqueue(root.handle);
            const std::array<std::size_t, 1> reference_slots = {child_field};
            for (std::size_t i = 0; valid_graph && i < work_.size(); ++i)
                heap.visit_fields(heap.find(work_[i]), reference_slots, enqueue);
            if (!valid_graph) return;
            for (const auto handle : work_) heap.mark(handle, heap.find(handle));
            heap.sweep([&](auto, auto) { ++reclaimed; });
        });
    return {valid_graph ? result : RendezvousRoots::Collect::InvalidRoot, reclaimed};
}

} // namespace neura::nvm
