#pragma once

#include "nvr/image.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace neura::nvm {

// Per-task in-place frame stack. Stored directly inside each ParallelTask so
// migrating tasks across worker threads never moves or reallocates call frames.
class ParallelFrameStack {
public:
    struct Frame {
        std::uint32_t function = 0;
        std::uint32_t current_block = 0;
        std::uint32_t caller_resume_block = 0;
        std::uint32_t return_slot = nvr::absent;
        std::uint32_t base_slot = 0;
        std::uint32_t slot_count = 0;
        std::uint64_t max_steps = 0;
        std::uint64_t steps_taken = 0;
        std::size_t region_depth_on_entry = 0;
        std::size_t hook_depth_on_entry = 0;
    };

    struct RegionEntry {
        std::uint64_t region_id = 0;
        std::size_t frame_depth = 0;
        std::size_t stack_cells_at_entry = 0;
        std::vector<std::uint64_t> handles;
    };

    struct HookEntry {
        std::uint32_t block = 0;
        std::uint32_t layout = 0;
        std::uint64_t handle = 0;
        std::size_t frame_depth = 0;
    };

    ParallelFrameStack() = default;

    ParallelFrameStack(const ParallelFrameStack&) = delete;
    ParallelFrameStack& operator=(const ParallelFrameStack&) = delete;
    ParallelFrameStack(ParallelFrameStack&&) = default;
    ParallelFrameStack& operator=(ParallelFrameStack&&) = default;

    bool push_frame(std::uint32_t function,
                    std::uint32_t entry_block,
                    std::uint32_t slot_count,
                    std::uint32_t caller_resume_block = 0,
                    std::uint32_t return_slot = nvr::absent,
                    std::uint64_t max_steps = 0) {
        // Reuse the storage of popped frames. Only flags need clearing:
        // reads and root walks always check them before using a value.
        const std::size_t base = total_slots();
        if (base + slot_count > slots_.size()) {
            slots_.resize(base + slot_count);
            initialized_.resize(base + slot_count);
        }
        if (slot_count) std::fill_n(initialized_.data() + base, slot_count, 0);

        Frame frame;
        frame.function = function;
        frame.current_block = entry_block;
        frame.caller_resume_block = caller_resume_block;
        frame.return_slot = return_slot;
        frame.base_slot = static_cast<std::uint32_t>(base);
        frame.slot_count = slot_count;
        frame.max_steps = max_steps;
        frame.steps_taken = 0;
        frame.region_depth_on_entry = regions_.size();
        frame.hook_depth_on_entry = hooks_.size();
        frames_.push_back(frame);
        if (max_steps) ++limited_frames_;
        return true;
    }

    void pop_frame() {
        if (frames_.empty()) {
            return;
        }
        const Frame popped = std::move(frames_.back());
        frames_.pop_back();
        if (popped.max_steps) --limited_frames_;
        if (popped.region_depth_on_entry < regions_.size()) {
            regions_.resize(popped.region_depth_on_entry);
        }
        if (popped.hook_depth_on_entry < hooks_.size()) {
            hooks_.resize(popped.hook_depth_on_entry);
        }
    }

    bool empty() const noexcept { return frames_.empty(); }
    std::size_t depth() const noexcept { return frames_.size(); }

    Frame& current() noexcept { return frames_.back(); }
    const Frame& current() const noexcept { return frames_.back(); }

    const std::vector<Frame>& frames() const noexcept { return frames_; }
    std::vector<Frame>& frames() noexcept { return frames_; }

    std::size_t total_slots() const noexcept {
        return frames_.empty() ? 0 : std::size_t{current().base_slot} + current().slot_count;
    }

    bool is_initialized(std::uint32_t local_slot) const noexcept {
        if (frames_.empty()) {
            return false;
        }
        const Frame& f = frames_.back();
        if (local_slot >= f.slot_count) {
            return false;
        }
        return initialized_[f.base_slot + local_slot] != 0;
    }

    std::uint64_t read_slot(std::uint32_t local_slot) const noexcept {
        const Frame& f = frames_.back();
        return slots_[f.base_slot + local_slot];
    }

    void write_slot(std::uint32_t local_slot, std::uint64_t value) noexcept {
        const Frame& f = frames_.back();
        if (local_slot < f.slot_count) {
            slots_[f.base_slot + local_slot] = value;
            initialized_[f.base_slot + local_slot] = 1;
        }
    }

    void clear_slot(std::uint32_t local_slot) noexcept {
        const Frame& f = frames_.back();
        if (local_slot < f.slot_count) {
            slots_[f.base_slot + local_slot] = 0;
            initialized_[f.base_slot + local_slot] = 0;
        }
    }

    std::uint64_t* current_slot_data() noexcept {
        if (frames_.empty() || frames_.back().slot_count == 0) {
            return nullptr;
        }
        return slots_.data() + frames_.back().base_slot;
    }

    std::uint8_t* current_init_data() noexcept {
        if (frames_.empty() || frames_.back().slot_count == 0) {
            return nullptr;
        }
        return initialized_.data() + frames_.back().base_slot;
    }

    // Writes result into the caller's target slot when returning from a call.
    void write_caller_slot(std::uint32_t local_slot, std::uint64_t value) noexcept {
        if (frames_.size() < 2 || local_slot == nvr::absent) {
            return;
        }
        const Frame& caller = frames_[frames_.size() - 2];
        if (local_slot < caller.slot_count) {
            slots_[caller.base_slot + local_slot] = value;
            initialized_[caller.base_slot + local_slot] = 1;
        }
    }

    bool has_step_ceiling() const noexcept { return limited_frames_ != 0; }

    // Charge every ancestor with a positive max_steps ceiling.
    bool charge_step_ceilings(std::uint64_t count = 1) noexcept {
        if (!has_step_ceiling()) return true;
        for (Frame& frame : frames_) {
            if (!frame.max_steps) continue;
            if (count > frame.max_steps - frame.steps_taken) return false;
            frame.steps_taken += count;
        }
        return true;
    }

    std::uint64_t push_region(std::size_t stack_cells_at_entry, std::uint64_t id = 0) {
        if (id == 0) {
            id = next_region_id_++;
        }
        regions_.push_back(RegionEntry{id, frames_.size(), stack_cells_at_entry, {}});
        return id;
    }

    RegionEntry* owner_of(std::uint64_t h) {
        for (auto& r : regions_) {
            if (std::ranges::find(r.handles, h) != r.handles.end()) return &r;
        }
        return nullptr;
    }

    RegionEntry* current_region() noexcept {
        return regions_.empty() ? nullptr : &regions_.back();
    }

    RegionEntry* find_region_by_id(std::uint64_t region_id) noexcept {
        for (auto it = regions_.rbegin(); it != regions_.rend(); ++it) {
            if (it->region_id == region_id) {
                return &(*it);
            }
        }
        return nullptr;
    }

    bool has_region() const noexcept { return !regions_.empty(); }

    RegionEntry pop_region() {
        RegionEntry entry = std::move(regions_.back());
        regions_.pop_back();
        return entry;
    }

    void push_hook(HookEntry hook) {
        hook.frame_depth = frames_.size();
        hooks_.push_back(std::move(hook));
    }

    bool has_hook() const noexcept { return !hooks_.empty(); }

    HookEntry pop_hook() {
        HookEntry h = std::move(hooks_.back());
        hooks_.pop_back();
        return h;
    }

    std::size_t current_frame_hook_count() const noexcept {
        if (frames_.empty()) {
            return hooks_.size();
        }
        return hooks_.size() - frames_.back().hook_depth_on_entry;
    }

    template <typename Fn>
    void visit_reference_roots(const nvr::Image& image, Fn&& fn) const {
        for (const Frame& frame : frames_) {
            if (frame.function >= image.functions.size()) {
                continue;
            }
            const auto& types = image.functions[frame.function].frame_types;
            const std::uint32_t count = std::min<std::uint32_t>(
                frame.slot_count, static_cast<std::uint32_t>(types.size()));
            for (std::uint32_t i = 0; i < count; ++i) {
                const std::uint32_t idx = frame.base_slot + i;
                if (initialized_[idx] == 0) {
                    continue;
                }
                const std::uint32_t tid = types[i];
                if (tid < image.types.size() && nvr::is_reference(image.types[tid].kind)) {
                    const std::uint64_t handle = slots_[idx];
                    if (handle != 0) {
                        fn(handle);
                    }
                }
            }
        }
        for (const RegionEntry& region : regions_) {
            for (const std::uint64_t handle : region.handles) {
                if (handle != 0) {
                    fn(handle);
                }
            }
        }
        for (const HookEntry& hook : hooks_) {
            if (hook.handle != 0) {
                fn(hook.handle);
            }
        }
    }

    void clear() noexcept {
        frames_.clear();
        limited_frames_ = 0;
        slots_.clear();
        initialized_.clear();
        regions_.clear();
        hooks_.clear();
        next_region_id_ = 1;
    }

private:
    std::size_t limited_frames_ = 0;
    std::vector<Frame> frames_;
    std::vector<std::uint64_t> slots_;
    std::vector<std::uint8_t> initialized_;
    std::vector<RegionEntry> regions_;
    std::vector<HookEntry> hooks_;
    std::uint32_t next_region_id_ = 1;
};

} // namespace neura::nvm
