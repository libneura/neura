// Browser UI continuation, version 1. Only language values, never an arena
// dump, a native address, a capability or a provider. The producer executes
// the *public web image* with no providers. The consumer is wasm-only, in a
// fresh instance bound to the verified image and the page's usual grants.
namespace {

void check_ui(bool ok) {
    if (!ok) throw std::invalid_argument("invalid or unsupported UI continuation");
}

constexpr std::uint64_t ui_cells = 1u << 22;
// Metadata records can occupy substantially more memory than their varints.
constexpr std::uint64_t ui_controls = 1u << 16;

// A numeric slot holds a width-canonical value, as a host completion must
// ("numeric completion exceeds its width"); Bool holds zero or one.
bool ui_scalar(const nvr::Type& type, std::uint64_t value) {
    switch (type.kind) {
    case nvr::TypeKind::Bool: return value <= 1;
    case nvr::TypeKind::Unsigned:
    case nvr::TypeKind::Signed:
    case nvr::TypeKind::Float:
    case nvr::TypeKind::BFloat: return (value & ~mask(type.width)) == 0;
    default: return true;
    }
}

#ifndef NEURA_WASM_RUNTIME
struct UiWriter {
    std::size_t limit;
    std::string bytes;

    void put(std::uint64_t value) {
        do {
            check_ui(bytes.size() < limit);
            bytes.push_back(static_cast<char>((value & 127) | (value > 127 ? 128 : 0)));
            value >>= 7;
        } while (value);
    }

    void text(std::string_view value) {
        put(value.size());
        check_ui(value.size() <= limit - bytes.size());
        bytes.append(value);
    }
};
#else
struct UiReader {
    std::string_view bytes;

    std::uint64_t take(std::uint64_t maximum = UINT64_MAX) {
        std::uint64_t value = 0;
        for (unsigned shift = 0;; shift += 7) {
            check_ui(!bytes.empty());
            const auto next = static_cast<unsigned char>(bytes.front());
            bytes.remove_prefix(1);
            check_ui(shift < 63 || next == 1);
            value |= std::uint64_t(next & 127) << shift;
            if (next < 128) {
                check_ui(value <= maximum && (!shift || next));
                return value;
            }
        }
    }

    std::string_view text() {
        const auto count = take(bytes.size());
        const auto result = bytes.substr(0, count);
        bytes.remove_prefix(count);
        return result;
    }
};
#endif

} // namespace

#ifndef NEURA_WASM_RUNTIME
std::string Execution::suspend_ui(std::size_t limit) {
    auto& s = *state_;
    check_ui(s.pending_ && !s.pending_started_ && s.scheduler_ && !s.parallel_ && s.arguments_.empty() &&
             s.image_.imports.at(s.pending_->import).name == "neura.ui.commit" &&
             s.frames_.hooks.empty() && s.soft_cells_.empty() && s.heap_.last_handle() <= ui_cells);
    auto& schedule = *s.scheduler_;
    check_ui(!schedule.deciding && schedule.next_id == 1 && !schedule.current && schedule.budgets.empty() &&
             schedule.next_timer == 1 && schedule.next_guard == 1 && schedule.next_channel == 1 &&
             schedule.deadlines.empty() && schedule.requests.empty() && schedule.started.empty());
    check_ui(s.frames_.regions.size() <= ui_controls && s.released_handles_.ranges().size() <= ui_controls &&
             s.current_task().scopes.size() <= ui_controls);
    s.collect({}, nullptr);
    const UiLayouts layouts(s.image_);
    UiWriter out{limit, {}};
    out.put(1);
    out.put(s.steps_);
    out.put(s.sequence_);
    out.put(s.initial_heap_.last);
    out.put(s.heap_.last_handle());
    out.put(s.heap_.last_identity());
    // Constant handles and the empty argv are reconstructed by start().
    s.heap_.for_each([&](std::uint64_t handle, Heap::Ref ref) {
        check_ui(!s.heap_.retained_storage(handle));
        if (handle <= s.initial_heap_.last) {
            check_ui(!s.heap_.identity(ref));
            return;
        }
        out.put(handle);
        const auto kind = s.heap_.kind(ref);
        out.put(static_cast<unsigned>(kind));
        out.put(s.heap_.type(ref));
        if (kind == EntryKind::Object) {
            check_ui(layouts.allows(s.heap_.type(ref), s.heap_.in_region(ref)));
            out.put(s.heap_.identity(ref));
            const auto& fields = s.image_.layouts.at(s.heap_.type(ref)).fields;
            for (std::uint32_t i = 0; i < s.heap_.field_count(ref); ++i) {
                out.put(s.heap_.initialized(ref, i));
                if (!s.heap_.initialized(ref, i)) continue;
                // The consumer accepts only canonical scalars (resume_ui).
                check_ui(ui_scalar(s.type(fields.at(i)), s.heap_.field(ref, i)));
                out.put(s.heap_.field(ref, i));
            }
        } else if (kind == EntryKind::Text || kind == EntryKind::Bytes) {
            out.text(s.heap_.text(ref));
        } else {
            if (kind == EntryKind::List) out.put(s.heap_.version(ref));
            out.put(s.heap_.length(ref));
            const auto type = s.heap_.type(ref);
            const auto* components = s.components_of(type);
            for (std::size_t i = 0; i < s.heap_.length(ref); ++i) {
                const auto element = components ? (*components)[i % components->size()] : s.type(type).reference;
                check_ui(ui_scalar(s.type(element), s.heap_.element(ref, i)));
                out.put(s.heap_.element(ref, i));
            }
        }
    });
    out.put(0);
    const auto slots = [&](auto values, auto initialized, std::size_t count, auto type_of) {
        for (std::size_t i = 0; i < count; ++i) {
            out.put(initialized[i]);
            if (!initialized[i]) continue;
            check_ui(ui_scalar(s.type(type_of(i)), values[i]));
            out.put(values[i]);
        }
    };
    slots(s.globals_.data(), s.global_initialized_.data(), s.globals_.size(),
          [&](std::size_t i) { return s.image_.globals[i].type; });
    out.put(s.frames_.size());
    for (std::size_t i = 0; i < s.frames_.size(); ++i) {
        const auto frame = s.frames_[i];
        check_ui(!frame.boundary);
        out.put(frame.function);
        out.put(frame.block);
        out.put(frame.return_slot);
        out.put(frame.return_block);
        const auto& types = s.image_.functions.at(frame.function).frame_types;
        slots(frame.slots, frame.initialized, types.size(), [&](std::size_t j) { return types[j]; });
    }
    out.put(s.pending_->import);
    out.put(s.region_serial_);
    const auto handles = [&](const auto& list) {
        for (auto h : list) out.put(h);
        out.put(0);
    };
    handles(s.static_handles_);
    out.put(s.frames_.regions.size());
    for (const auto& region : s.frames_.regions) {
        out.put(region.token);
        out.put(region.depth);
        handles(region.handles);
    }
    out.put(s.released_handles_.ranges().size());
    for (auto [first, last] : s.released_handles_.ranges()) {
        out.put(first);
        out.put(last);
    }
    out.put(schedule.polls);
    out.put(schedule.ticks);
    out.put(schedule.next_scope);
    const auto& scopes = s.current_task().scopes;
    out.put(scopes.size());
    for (const auto& scope : scopes) {
        check_ui(!schedule.scopes.at(scope.id).cancelled && scope.children.empty());
        out.put(scope.id);
        out.put(scope.frame_depth);
    }
    return std::move(out.bytes);
}
#else
void Execution::resume_ui(std::string_view bytes) try {
    auto& s = *state_;
    check_ui(bytes.size() <= ui_cells);
    const UiLayouts layouts(s.image_);
    UiReader in{bytes};
    check_ui(!s.started_ && s.arguments_.empty() && s.image_.transferable_layouts && in.take() == 1);
    s.start();
    s.steps_ = in.take(std::min<std::uint64_t>(s.limits_.max_steps, 10'000'000));
    s.sequence_ = in.take(s.steps_);
    check_ui(s.sequence_ && in.take() == s.initial_heap_.last);
    auto& heap = s.heap_;
    const auto last = in.take(std::min(s.limits_.max_handles, ui_cells));
    check_ui(last >= heap.last_handle());
    const auto identities = in.take(last);
    std::vector<bool> assigned(identities + 1);
    std::uint64_t cells = 0;
    const auto charge = [&](std::uint64_t count) {
        cells += count;
        check_ui(cells <= ui_cells + (1u << 20));
    };
    while (const auto handle = in.take(last)) {
        heap.restore_watermark(handle - 1);
        const auto kind = static_cast<EntryKind>(in.take(static_cast<unsigned>(EntryKind::Bytes)));
        const auto type = static_cast<std::uint32_t>(in.take(UINT32_MAX));
        if (kind == EntryKind::Object) {
            check_ui(layouts.allows(type));
            const auto fields = s.image_.layouts[type].fields.size();
            charge(1 + fields);
            heap.create_object(type, fields);
            const auto ref = heap.find(handle);
            const auto identity = in.take(identities);
            check_ui(!identity || !assigned[identity]);
            assigned[identity] = true;
            heap.restore_identity(ref, identity);
            for (std::uint32_t i = 0; i < fields; ++i) if (in.take(1)) heap.set_field(ref, i, in.take());
        } else {
            const auto actual = s.image_.types.at(type).kind;
            if (kind == EntryKind::Text || kind == EntryKind::Bytes) {
                check_ui(actual == (kind == EntryKind::Text ? nvr::TypeKind::Text : nvr::TypeKind::Bytes));
                const auto value = in.text();
                charge(1 + value.size());
                check_ui(kind != EntryKind::Text || nvr::valid_utf8(value));
                heap.create_text(kind, type, value);
            } else {
                check_ui(actual == (kind == EntryKind::List ? nvr::TypeKind::List : nvr::TypeKind::Array));
                const auto version = kind == EntryKind::List ? in.take() : 0;
                const auto count = in.take(in.bytes.size());
                charge(1 + count);
                if (const auto* fields = s.components_of(type)) check_ui(!fields->empty() && count % fields->size() == 0);
                std::vector<std::uint64_t> values(count);
                for (auto& value : values) value = in.take();
                heap.create_collection(kind, type, s.collection_width(type), values);
                if (kind == EntryKind::List) heap.restore_version(heap.find(handle), version);
            }
        }
    }
    heap.restore_watermark(last);
    heap.restore_identity_counter(identities);
    const auto slots = [&](auto values, auto initialized, std::size_t count) {
        for (std::size_t i = 0; i < count; ++i) {
            initialized[i] = in.take(1);
            values[i] = initialized[i] ? in.take() : 0;
        }
    };
    slots(s.globals_.data(), s.global_initialized_.data(), s.globals_.size());
    const auto depth = in.take(std::min<unsigned>(1024, s.limits_.max_frames));
    check_ui(depth != 0);
    s.frames_ = State::FrameStack{};
    s.live_cells_ = 0;
    const auto exits = [&]() -> const auto& {
        auto frame = s.frames_.back();
        return s.image_.functions.at(frame.function).blocks.at(frame.block).exits;
    };
    for (std::size_t i = 0; i < depth; ++i) {
        const auto function = static_cast<std::uint32_t>(in.take(UINT32_MAX));
        const auto block = static_cast<std::uint32_t>(in.take(UINT32_MAX));
        const auto slot = static_cast<std::uint32_t>(in.take(UINT32_MAX));
        const auto resume = static_cast<std::uint32_t>(in.take(UINT32_MAX));
        const auto& fn = s.image_.functions.at(function);
        check_ui(block < fn.blocks.size());
        if (!i) check_ui(function == s.image_.entry && slot == nvr::absent && !resume);
        else check_ui(std::ranges::any_of(exits(), [&](const auto& exit) {
            return exit.kind == nvr::ExitKind::Call && exit.target == function &&
                   exit.result_slot == slot && exit.resume == resume;
        }));
        charge(s.frame_cells(function));
        s.live_cells_ += s.frame_cells(function);
        s.make_frame(s.frames_, function, {}, slot, resume);
        auto frame = s.frames_.back();
        frame.block = block;
        slots(frame.slots, frame.initialized, fn.frame_types.size());
    }
    const auto service = in.take(UINT32_MAX);
    check_ui(s.image_.imports.at(service).name == "neura.ui.commit");
    for (const auto& exit : exits()) {
        if (exit.kind == nvr::ExitKind::Host && exit.target == service) {
            check_ui(!s.pending_);
            s.pending_ = State::Pending{exit.target, exit.result_slot, exit.resume, exit.error_slot, exit.error_resume};
        }
    }
    check_ui(s.pending_.has_value());
    s.region_serial_ = in.take(s.steps_);
    const auto handles = [&](auto& list) {
        std::size_t prefix = 0;
        while (const auto h = in.take(last)) {
            if (prefix < list.size()) {
                check_ui(list[prefix++] == h);
                continue;
            }
            const auto ref = heap.find(h);
            check_ui(ref && !heap.in_region(ref) && (list.empty() || list.back() < h));
            s.adopt(list, h);
            ++prefix;
        }
        check_ui(list.size() == prefix);
    };
    handles(s.static_handles_);
    for (auto n = in.take(std::min(ui_controls, s.region_serial_)); n; --n) {
        State::StorageRegion region;
        region.token = in.take(s.region_serial_);
        region.depth = in.take(depth);
        check_ui(region.depth && region.token && (s.frames_.regions.empty() ||
                 (region.depth >= s.frames_.regions.back().depth && region.token > s.frames_.regions.back().token)));
        handles(region.handles);
        s.frames_.regions.push_back(std::move(region));
    }
    std::uint64_t previous = 0;
    for (auto n = in.take(std::min(last, ui_controls)); n; --n) {
        const auto first = in.take(last);
        const auto end = in.take(last);
        check_ui(first > previous && end >= first);
        s.released_handles_.restore(first, end);
        previous = end;
    }
    auto& schedule = *s.scheduler_;
    schedule.polls = in.take(s.steps_);
    schedule.ticks = in.take(s.steps_);
    schedule.next_scope = in.take(s.steps_ + 1);
    check_ui(schedule.next_scope != 0);
    auto& scopes = s.current_task().scopes;
    for (auto n = in.take(std::min(ui_controls, schedule.next_scope - 1)); n; --n) {
        const auto id = in.take(schedule.next_scope);
        const auto owner = static_cast<std::size_t>(in.take(depth));
        check_ui(id && id < schedule.next_scope && owner && schedule.scopes.try_emplace(id).second);
        check_ui(scopes.empty() || (id > scopes.back().id && owner >= scopes.back().frame_depth));
        scopes.push_back({id, owner, 0, {}});
    }
    check_ui(in.bytes.empty());
    // Validate edges after allocation. A language program can hold a
    // dangling alias after explicit destruction. It must stay a trap on
    // use and can never become an alias for a future allocation.
    const auto validate = [&](std::uint32_t type, std::uint64_t value) {
        const auto kind = s.type(type).kind;
        check_ui(ui_scalar(s.type(type), value));
        if (!value || !nvr::is_reference(kind)) return;
        check_ui(value <= last);
        if (const auto target = heap.find(value)) check_ui(s.compatible(target, type));
    };
    for (std::size_t i = 0; i < s.globals_.size(); ++i)
        if (s.global_initialized_[i]) validate(s.image_.globals[i].type, s.globals_[i]);
    for (std::size_t i = 0; i < depth; ++i) {
        const auto frame = s.frames_[i];
        const auto& types = s.image_.functions[frame.function].frame_types;
        for (std::size_t j = 0; j < types.size(); ++j)
            if (frame.initialized[j]) validate(types[j], frame.slots[j]);
    }
    s.live_stack_cells_ = 0;
    heap.for_each([&](std::uint64_t h, Heap::Ref ref) {
        check_ui(!s.released_handles_.contains(h));
        const auto type = heap.type(ref);
        if (heap.kind(ref) == EntryKind::Object) {
            // Constants came from start(), not the continuation.
            if (h > s.initial_heap_.last) check_ui(layouts.allows(type, heap.in_region(ref)));
            const auto& fields = s.image_.layouts[type].fields;
            for (std::uint32_t i = 0; i < fields.size(); ++i)
                if (heap.initialized(ref, i)) validate(fields[i], heap.field(ref, i));
        } else if (heap.kind(ref) == EntryKind::List || heap.kind(ref) == EntryKind::Array) {
            const auto* fields = s.components_of(type);
            for (std::size_t i = 0; i < heap.length(ref); ++i)
                validate(fields ? (*fields)[i % fields->size()] : s.type(type).reference, heap.element(ref, i));
        }
        (heap.in_region(ref) ? s.live_stack_cells_ : s.live_cells_) += heap.cells(ref);
    });
    check_ui(s.live_cells_ <= s.limits_.max_heap_cells && s.live_stack_cells_ <= s.limits_.max_stack_cells);
    s.peak_stack_cells_ = s.live_stack_cells_;
    s.peak_cells_ = s.live_cells_;
    s.next_collection_ = std::min(s.limits_.max_heap_cells, s.live_cells_ + s.soft_window(s.live_cells_));
    s.complete(HostCompletion::ok({}));
    check_ui(!s.finished_);
} catch (const Fault&) {
    throw std::invalid_argument("invalid UI continuation state");
}
#endif
