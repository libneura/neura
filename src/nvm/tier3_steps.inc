// Tier 3, the executor's side (src/nvm/tier3.hpp). Included inside
// Execution::State in machine.cpp.
//
// A native program is one function program turned into SSA with a lazily
// written frame. The run enters it where it would enter the program
// (run_regions), and an interpreted program transfers to it at a checkpoint:
// at its Budget, once the program's checkpoint arrivals reach the cache's
// threshold, run_program ends its activation as a Leave at that block, and
// the dispatcher's next entry runs the native program. The same happens at a
// Call whose callee has native code and a Return into a caller that has.
//
// What a native activation does is what run_program does, op for op, with
// these differences in where things are kept:
//
// - Slots live in SSA values, and the frame is written at WriteBack (before a
//   helper and a call), by the return helper in the caller's result slots
//   (machine code that pops a frame itself leaves them), and by
//   deoptimization, which materializes every frame its FrameState describes
//   (tier3_deoptimize, the code the IR interpreter and the native stubs of
//   a later stage share).
// - Blocks are counted by an SSA counter C that crosses native calls in the
//   context; steps are added to the run's at the points reference code can
//   read them: a helper, a call, a return, and every ending (tier3_count).
// - A Budget compares C + K + P with the room, which tier3_room computes from
//   the run's steps and the allowance after each of these where native code
//   goes on: it holds what remains of the step limit and of the block
//   allowance for this activation chain.
//
// A run with a scheduler uses the Tasks variant, where the run allows it
// (tier3_tasks_allowed), and otherwise the program interpreter. Its C counts
// the polls too (tier3::packed), its Budgets also keep the quantum, and every
// push and pop accounts for the frame's cells as push_frame and commit_exit's
// Return do. Under NEURA_TIER_CHECK=1 the region check runs the checkable
// variant (tier3::Variant), whose writes go through state(), which logs them
// for the check.

    bool tier3_ready() const { return tier3_ && (!scheduler_ || tier3_tasks_); }

    // The reference scheduler's ordinary run of an image with tasks: without
    // the region check, a journal and the modes that collect evidence. Those
    // follow each task operation, which only the scheduler's own path reports.
    bool ordinary_task_run() const {
        return image_.transferable_layouts && !item_ &&
               limits_.scheduler_execution == SchedulerExecution::Reference && !tier_check_ &&
               !gc_journal_.has_value() && !limits_.graph_device && !limits_.block_observer &&
               !limits_.background_heap_release && !limits_.verify_background_mark &&
               !limits_.verify_concurrent_object_mark && !limits_.scalar_pair_evidence &&
               !limits_.channel_commit_observer && !limits_.join_commit_observer && !limits_.observable_stream &&
               !limits_.worker_heap_read_evidence && !limits_.scoped_app_request_steps &&
               !limits_.scoped_app_credit_lanes && !limits_.reference_pair_reservation && !limits_.prepared_spawn_evidence;
    }

    // Whether native programs may run beside this run's scheduler: in an
    // ordinary run with the serial collector. The profile and every other run
    // keep the program interpreter.
    bool tier3_tasks_allowed() const { return ordinary_task_run() && !limits_.profile && !concurrent_gc_; }

    // The condition of poll() for a task that keeps running past its quantum.
    // A helper that makes another task runnable computes the room again. Any
    // other channel operation that would wake one leaves native code while
    // this holds. Arming a deadline and parking on a request always leave it.
    bool tier3_task_alone() const {
        return scheduler_->runnable.empty() && scheduler_->deadlines.empty() && scheduler_->requests.empty();
    }

    // The variant of native programs this run uses (tier3::Variant): under
    // --profile one that inlines nothing, so that every call and return
    // attributes its steps as the reference does; under NEURA_TIER_CHECK=1
    // the checkable one, which the region check runs.
    tier3::Variant tier3_variant() const {
        if (tier3_tasks_) return tier3::Variant::Tasks;
        if (limits_.profile) return tier3::Variant::Profile;
        if (tier_check_) return tier3::Variant::Checkable;
        if (concurrent_gc_) return tier3_full_frames_ ? tier3::Variant::Concurrent : tier3::Variant::ConcurrentSparse;
        // This is a per-run variant, not a per-epoch switch: already compiled
        // frames can remain active as collections start or end a log.
        if (gc_journal_.has_value()) return tier3::Variant::Journal;
        return tier3_full_frames_ ? tier3::Variant::Standard : tier3::Variant::SparseFrames;
    }

    // The rare paths of tier3_code are out of line: it runs before every native
    // entry and finds the code there most times.
    //
    // The code a run starts with where loops of the function failed their
    // preflights in earlier runs: this one has seen no failure, so it need not
    // wait for a build, and has `code` until the checked code is there.
    NEURA_OUT_OF_LINE
    const tier3::Program* tier3_checked_start(const tier2::Region& program, tier3::Variant variant,
                                              const tier3::Program* code) {
        const TierTimes::Scope timing(times_, TierTimes::Category::Tier1);
        std::vector<tier3::LoopSite> sites;
        const auto* checked_code = tier_->checked_start(program, variant, sites);
        if (checked_code == nullptr) return code;
        auto& checked = tier3_checked_loops_[program.function];
        checked.sites = std::move(sites);
        checked.compiled_sites = checked.sites.size();
        checked.versions.emplace(&program, checked_code);
        return checked_code;
    }

    NEURA_OUT_OF_LINE
    const tier3::Program* tier3_new_code(const tier2::Region& program, tier3::Variant variant, std::uint64_t arrivals) {
        if (!tier_->native_ready(program, arrivals)) return nullptr;
        // Building the program is timed as tier 1 (--tier-stats).
        const TierTimes::Scope timing(times_, TierTimes::Category::Tier1);
        return tier_->compile_native(program, variant);
    }

    // The code in the cache, or null, and what tier3_code does about it.
    const tier3::Program* tier3_cached_code(const tier2::Region& program, tier3::Variant variant, bool count) {
        if (const auto* code = tier_->native_code(program, variant)) {
            return tier_->starts_checked(program.function) ? tier3_checked_start(program, variant, code) : code;
        }
        if (!count) return nullptr;
        const auto arrivals = tier_->count_native(program.program_id);
        return arrivals < tier_->options().native_after ? nullptr : tier3_new_code(program, variant, arrivals);
    }

    // tier3_code once a loop of any function failed its preflights in this run,
    // or the code of one is to be made again.
    NEURA_OUT_OF_LINE
    const tier3::Program* tier3_revised_code(const tier2::Region& program, tier3::Variant variant, bool count) {
        if (!tier3_checked_loops_.empty()) {
            const auto found = tier3_checked_loops_.find(program.function);
            if (found != tier3_checked_loops_.end()) {
                auto& checked = found->second;
                if (checked.compiled_sites != checked.sites.size()) {
                    // The failure that adds an exclusion clears the callee
                    // cell and unwinds the entire native chain before the
                    // next lookup.
                    checked.versions.clear();
                    checked.compiled_sites = checked.sites.size();
                }
                auto version = checked.versions.find(&program);
                if (version == checked.versions.end()) {
                    const TierTimes::Scope timing(times_, TierTimes::Category::Tier1);
                    const auto checked_code = tier_->checked_native(program, variant, checked.sites);
                    // Another run is building it: tier 1 goes on until then.
                    if (!checked_code.ready) return nullptr;
                    version = checked.versions.emplace(&program, checked_code.code).first;
                }
                return version->second;
            }
        }
        for (const auto kind : {tier3::LeftOut::Call, tier3::LeftOut::Targets}) {
            if (tier3_retiring_.erase({program.function, kind}) == 0) continue;
            const TierTimes::Scope timing(times_, TierTimes::Category::Tier1);
            if (const auto* code = tier_->retire_call_exits(program, variant, kind)) return code;
        }
        return tier3_cached_code(program, variant, count);
    }

    // The native code of `program`, or null. At a checkpoint (`count`), an
    // arrival is counted and the program is turned native once the cache's
    // threshold is reached.
    const tier3::Program* tier3_code(const tier2::Region& program, bool count) {
        if (!tier3_ready()) return nullptr;
        // A dump request is served at a poll, which native code only counts:
        // the program interpreter runs until it is served.
        if (tier3_tasks_ && limits_.task_dump && limits_.task_dump->waiting()) return nullptr;
        const auto variant = tier3_variant();
        if (!tier3_checked_loops_.empty() || !tier3_retiring_.empty()) return tier3_revised_code(program, variant, count);
        return tier3_cached_code(program, variant, count);
    }

    void tier3_note_preflight_failure(std::uint32_t function, tier3::LoopSite site) {
        // Count failures at the original loop header, including across OSR,
        // direct native entry and Tier 2 program refreshes. Other runs using
        // the same cache count for themselves; those that begin after a run
        // has reached the limit start with the checked code (tier3_code).
        // One failure is enough for the guards of a loop's inputs: the size a
        // program works on does not change back, and the call that failed goes
        // on in the code of a loop entry.
        const unsigned failure_limit = site.inputs ? 1 : 3;
        auto& failures = tier3_preflight_failures_[{function, site}];
        if (failures >= failure_limit || ++failures != failure_limit) return;
        tier3_checked_loops_[function].sites.push_back(site);
        if (tier_) tier_->note_failed_loop(function, site);
        if (function < tier3_cells_.size()) tier3_cells_[function] = {};
        ++native_counts_.loop_preflight_backoffs;
    }

    // An infrequent edge can turn hot, in one run or a little in each of many
    // (TierCache::note_call_exit). The next entry has the cache replace
    // the code, for every run: one that is made again by each run would cost
    // a process that runs the program many times a compilation each time.
    // The count starts again, for a run that got the old code once more
    // while another thread made the new one. Each kind counts by itself: code
    // that is often left at a new target loses nothing where a call is rare.
    static constexpr unsigned exit_limit = 32;
    void tier3_note_call_exit(std::uint32_t function) {
        const bool often = tier_ && tier_->note_call_exit(function, tier3::LeftOut::Call);
        if (++tier3_call_exits_[{function, tier3::LeftOut::Call}] == exit_limit || often) {
            tier3_retire(function, tier3::LeftOut::Call);
        }
    }

    // An exit at a target that the code of `function` leaves out at a dispatch
    // of `program`, and its tag where that is known. The code built next
    // waits until it can do more with that target than call it, and only then
    // is the target recorded, for every graph with this dispatch: one that
    // hardly ever comes is not worth a test in them.
    void tier3_note_target_exit(std::uint32_t function, const tier2::Region& program, std::uint32_t table,
                                std::optional<std::uint64_t> tag) {
        const bool often = tier_ && tier_->note_call_exit(function, tier3::LeftOut::Targets);
        const auto exits = ++tier3_call_exits_[{function, tier3::LeftOut::Targets}];
        if (!often && exits % exit_limit != 0) return;
        const bool ready = !tier_ || (tag && tier_->target_ready(program, table, *tag));
        if (!often && !ready && !tier_->many_target_exits(function)) return;
        if (auto* record = tier_ ? tier_->dispatch_record(program, table) : nullptr) {
            // The interpreter can record the tag as well before the new code runs.
            record->late.store(true, std::memory_order_relaxed);
            if (tag && ready) record->record(*tag);
        }
        tier3_retire(function, tier3::LeftOut::Targets);
    }

    void tier3_retire(std::uint32_t function, tier3::LeftOut kind) {
        tier3_call_exits_[{function, kind}] = 0;
        tier3_retiring_.emplace(function, kind);
        if (function < tier3_cells_.size()) tier3_cells_[function] = {};
    }

    // The speculation record of a Dispatch op (tier3::DispatchRecord): kept
    // only while tier 3 is on, read only by the inliner.
    void tier3_record(const tier2::Region& program, std::uint32_t table, std::uint64_t tag) {
        if (auto* record = tier_->dispatch_record(program, table)) record->record(tag);
    }

    static void tier3_record_dispatch(tier3::Context* context, const tier2::Region* program, std::uint32_t table,
                                      std::uint64_t tag) {
        tier3_self(context).tier3_record(*program, table, tag);
    }

    // Adds the blocks and kernel steps since the last flush to the run's
    // steps, and under --profile to the running frame's function (R4). The
    // room is then out of date: only for a caller that works it out later
    // (tier3_room), or after which no code of this activation runs.
    void tier3_count(tier3::Context& context) {
        const auto total = context.C + context.K;
        if (total != context.flushed) {
            auto count = total - context.flushed;
            if (tier3_tasks_) {
                auto& polls = scheduler_->polls;
                polls += tier3::packed::polls(count);
                // As poll(): the count of a task that is alone starts again
                // each time it reaches the quantum.
                if (tier3_alone_ && polls >= limits_.task_quantum) polls %= std::max<std::uint64_t>(1, limits_.task_quantum);
                count = tier3::packed::steps(count);
            }
            steps_ += count;
            if (limits_.profile) {
                if (function_steps_.size() != image_.functions.size()) function_steps_.resize(image_.functions.size());
                function_steps_[frames_.back().function] += count;
            }
            tier_steps_.region += count;
            region_counts_.program_steps += count;
            native_counts_.steps += count;
            // Only the cache's statistics read a plan's steps; a run without
            // a cache (Execution::tier3_run, for tests) has none to feed.
            if (context.region && tier_ && tier_->options().record_statistics) {
                // The plan of the program last flushed to, kept: a block plan
                // does not move once made.
                if (context.region != tier3_plan_region_) {
                    tier3_plan_ = &block_plan(context.region->function, context.region->entry);
                    tier3_plan_region_ = context.region;
                }
                tier3_plan_->region_steps += count;
            }
            context.flushed = total;
        }
    }

    // tier3_count, and the room for code that goes on.
    void tier3_flush(tier3::Context& context) {
        tier3_count(context);
        tier3_room(context);
    }

    // The steps a Budget may let pass: what remains of the step limit (the
    // steps already flushed are in `steps_`) and the allowance, in blocks.
    // The room is for C: the kernel steps the chain charged up to now (the
    // context's K, part of `flushed`) are taken off. A Budget of a function
    // without inline kernels, where K does not change, compares C + P with it;
    // one of a function with them, C + (K - context.K) + P.
    void tier3_room(tier3::Context& context) {
        const auto left = limits_.max_steps - std::min(steps_, limits_.max_steps);
        const auto base = context.flushed - std::min(context.K, context.flushed);
        if (limits_.request_cancelled) {
            // The allowance counts blocks, but the clock is due by steps: those
            // a kernel charged come off what is left until the next reading.
            const auto blocks = tier3_tasks_ ? tier3::packed::steps(base) : base;
            const auto due = request_due_at();
            const auto until = due - std::min(steps_, due);
            if (until < std::numeric_limits<std::uint64_t>::max() - blocks) {
                context.allowance = std::min(context.allowance, blocks + until);
            }
        }
        if (tier3_tasks_) {
            namespace packed = tier3::packed;
            const auto steps_room = std::min(packed::steps(base) + std::min(left, packed::chain_steps),
                                             std::min(context.allowance, packed::chain_steps));
            // Below the quantum: the poll that reaches it is tier 1's, which
            // ends the turn or, for a task that is alone, does not.
            tier3_alone_ = tier3_task_alone();
            const auto quantum = std::uint64_t{limits_.task_quantum};
            const auto polls_left = quantum - std::min(scheduler_->polls + 1, quantum);
            const auto polls_room =
                tier3_alone_ ? packed::unbounded_polls : packed::polls(base) + std::min(polls_left, packed::unbounded_polls);
            context.room = packed::room(steps_room, polls_room);
            return;
        }
        const auto limit = left > std::numeric_limits<std::uint64_t>::max() - base
                               ? std::numeric_limits<std::uint64_t>::max()
                               : left + base;
        context.room = std::min(limit, context.allowance);
    }

    // Task switches and hook operations leave the activation chain. Bind
    // the running task once per entry, including after a park and resume.
    // A hook in progress keeps all scheduler operations on the slow path.
    tier3::Context& tier3_begin() {
        auto& context = tier3_context_;
        context.owner = this;
        context.receipt = task_operations_in_place_ && scheduler_ && frames_.hooks.empty() ? &current_task().receipt : nullptr;
        context.helpers = &tier3_helpers_;
        context.C = 0;
        context.K = 0;
        context.flushed = 0;
        return context;
    }

    static State& tier3_self(tier3::Context* context) { return *static_cast<State*>(context->owner); }

    static void tier3_frame(tier3::Context* context, std::uint64_t** slots, std::uint8_t** initialized) {
        auto frame = tier3_self(context).frames_.back();
        *slots = frame.slots;
        *initialized = frame.initialized;
    }

    static std::uint64_t tier3_run_constant(tier3::Context* context, std::uint32_t index) {
        return tier3_self(context).const_values_[index];
    }

    // The helper's arguments, copied word by word: native code has just
    // stored them as separate words, and a wide load would span two of those
    // stores and wait for both. Vectorization is off for the loop so that it
    // stays 8-byte loads and stores. The vector is resized only when the count
    // changes and keeps its capacity.
    void tier3_copy_arguments(const std::uint64_t* arguments, std::uint32_t count) {
        if (region_arguments_.size() != count) region_arguments_.resize(count);
        std::uint64_t* target = region_arguments_.data();
#if defined(__clang__)
#pragma clang loop vectorize(disable) interleave(disable)
#elif defined(__GNUC__) && __GNUC__ >= 14
#pragma GCC novector
#endif
        for (std::uint32_t i = 0; i < count; ++i) {
            target[i] = arguments[i];
        }
    }

    // No task switch, collection, observed event or poll. Only in an ordinary
    // run: in any other the operation would be missing from the evidence.
    // On refusal leave the task intact for tier 1 to rerun the block.
    tier3::Status tier3_task_operation(const nvr::Exit& exit, const std::uint64_t* arguments,
                                       std::uint32_t count, std::uint64_t* result) {
        using Status = tier3::Status;
        if (!task_operations_in_place_ || !scheduler_ || !frames_.hooks.empty()) return Status::Fault;
        auto& task = current_task();
        switch (exit.scheduler) {
        case nvr::SchedulerOp::TaskCancelled:
            *result = cancelled(task.context);
            break;
        case nvr::SchedulerOp::TaskDeadline:
            *result = static_cast<std::uint64_t>(deadline_of(task.context));
            break;
        case nvr::SchedulerOp::Take:
            if (count != 1 || !task.receipt.ready ||
                !types_.assignable(task.receipt.type, static_cast<std::uint32_t>(arguments[0]))) return Status::Fault;
            *result = task.receipt.value;
            task.receipt.ready = false;
            break;
        case nvr::SchedulerOp::ChannelSend:
        case nvr::SchedulerOp::ChannelReceive: {
            if (limits_.observer || fleet_heap_) return Status::Fault;
            const bool send = exit.scheduler == nvr::SchedulerOp::ChannelSend;
            if (count != (send ? 2U : 1U)) return Status::Fault;
            auto& last = send ? scheduler_->last_send : scheduler_->last_receive;
            if (last.handle != arguments[0] || !last.queue) {
                auto& opened = channel(arguments[0]);
                if (nvr::is_reference(type(opened.type).kind)) return Status::Fault;
                last = {arguments[0], &opened};
            }
            auto& queue = *last.queue;
            if (queue.closed) return Status::Fault;
            if (send && exit.arguments[1].type != queue.type &&
                !types_.assignable(exit.arguments[1].type, queue.type)) return Status::Fault;
            const auto& peers = send ? queue.receivers : queue.senders;
            if (!peers.empty()) {
                // Only a turn already bounded by its quantum can wake a
                // peer. A plain FIFO waiter guarantees a handoff or refill
                // without blocking, running another task or collecting.
                if (tier3_alone_ || peers.front().select_arm() || resident_scope_) return Status::Fault;
                const ReferenceTurn turn{scheduler_->current, task, frames_};
                const auto outcome = send ? try_send(turn, arguments[0], queue, arguments[1])
                                          : try_receive(turn, arguments[0], queue);
                if (outcome != Attempt::Done) return Status::Fault;
            } else if (send) {
                if (queue.buffer.size() >= queue.capacity || scheduler_->queued >= limits_.max_queued_messages ||
                    !allocates_quietly(1)) return Status::Fault;
                buffer_message(queue, arguments[1]);
            } else {
                if (queue.buffer.empty()) return Status::Fault;
                stash(task, unbuffer_message(queue), queue.type);
            }
            *result = static_cast<std::uint64_t>(nvr::SchedulerOutcome::Done);
            break;
        }
        default: return Status::Fault;
        }
        return Status::Ok;
    }

    // An inline state operation: its Fault is the deoptimization the program
    // interpreter makes, any other exception is kept for the executor.
    static tier3::Status tier3_state(tier3::Context* context, const nvr::Exit* exit, const std::uint64_t* arguments,
                                     std::uint32_t count, std::uint64_t* result) {
        auto& self = tier3_self(context);
        try {
            if (exit->kind == nvr::ExitKind::Scheduler)
                return self.tier3_task_operation(*exit, arguments, count, result);
            self.tier3_copy_arguments(arguments, count);
            *result = self.state(*exit, self.region_arguments_);
            return tier3::Status::Ok;
        } catch (const Fault&) {
            return tier3::Status::Fault;
        } catch (...) {
            self.region_exception_ = std::current_exception();
            return tier3::Status::Exception;
        }
    }

    static tier3::Status tier3_check_reference(tier3::Context* context, std::uint32_t type_index,
                                               std::uint64_t bits) {
        auto& self = tier3_self(context);
        try {
            if (!(self.type(type_index).kind == nvr::TypeKind::Object && bits == 0 && self.image_.minor_version >= 2)) {
                self.typed_entry(bits, type_index);
            }
            return tier3::Status::Ok;
        } catch (const Fault&) {
            return tier3::Status::Fault;
        } catch (...) {
            self.region_exception_ = std::current_exception();
            return tier3::Status::Exception;
        }
    }

    // R3: the block's step is in the context's counts; it is added to the
    // run's before the reference state operation runs, whose fault is the
    // run's trap, the block having been charged.
    static tier3::Status tier3_helper(tier3::Context* context, const nvr::Exit* exit, const std::uint64_t* arguments,
                                      std::uint32_t count, std::uint64_t* result) {
        auto& self = tier3_self(context);
        // Every way out with Ok works out the room, here or in the helper of
        // the exit.
        self.tier3_count(*context);
        if (exit->kind != nvr::ExitKind::State) return tier3_event_helper(context, *exit, arguments, count, result);
        if (exit->operation == nvr::StateOp::AllocateObject) ++self.native_counts_.slow_allocations;
        if (exit->operation == nvr::StateOp::AppendElement) ++self.native_counts_.slow_appends;
        try {
            if (exit->operation == nvr::StateOp::AllocateObject && count != 0) {
                // The outcome of a kernel that native code called directly:
                // an image's own allocation takes no arguments. Its fields
                // are scalars (detail::kernel_outcome), so there is no root.
                *result = self.allocate_object(static_cast<std::uint32_t>(exit->immediate), {arguments, count}, {});
            } else {
                self.tier3_copy_arguments(arguments, count);
                *result = self.state(*exit, self.region_arguments_);
            }
        } catch (const Fault& failure) {
            self.trap(failure);
            ++self.region_counts_.traps;
            ++self.native_counts_.traps;
            return tier3::Status::Trapped;
        } catch (...) {
            self.region_exception_ = std::current_exception();
            return tier3::Status::Exception;
        }
        ++self.region_counts_.helpers;
        if (exit->operation == nvr::StateOp::Kernel) ++self.native_counts_.kernel_helpers;
        // A state helper may charge steps of its own.
        self.tier3_room(*context);
        return tier3::Status::Ok;
    }

    // The helpers of exits that are no state operations. Out of line, so that
    // the state operations, which are most helpers, do not pay for them.
    NEURA_OUT_OF_LINE static tier3::Status tier3_event_helper(tier3::Context* context, const nvr::Exit& exit,
                                                              const std::uint64_t* arguments, std::uint32_t count,
                                                              std::uint64_t* result) {
        if (exit.kind == nvr::ExitKind::Host) return tier3_host(context, exit, arguments, count, result);
        return tier3_scheduler_helper(context, exit, arguments, count, result);
    }

    // A scheduler operation that a program runs as a helper (tier2::scheduler_read,
    // tier2::channel_transfer).
    NEURA_OUT_OF_LINE static tier3::Status tier3_scheduler_helper(tier3::Context* context, const nvr::Exit& exit,
                                                                  const std::uint64_t* arguments, std::uint32_t count,
                                                                  std::uint64_t* result) {
        auto& self = tier3_self(context);
        try {
            self.tier3_copy_arguments(arguments, count);
            *result = self.program_helper(exit, self.region_arguments_);
        } catch (const Fault& failure) {
            self.trap(failure);
            ++self.region_counts_.traps;
            ++self.native_counts_.traps;
            return tier3::Status::Trapped;
        } catch (...) {
            self.region_exception_ = std::current_exception();
            return tier3::Status::Exception;
        }
        ++self.region_counts_.helpers;
        if (self.ends_program(exit)) {
            context->next_block = exit.resume;
            return tier3::Status::Left;
        }
        // The operation may have woken a task.
        self.tier3_room(*context);
        return tier3::Status::Ok;
    }

    // A host request made from inside native code, once the block's commit is
    // in the frame and its step in the run's steps: what step(), the runner's
    // loop (serve, complete) and the start of the next advance() do around the
    // event, in their order. `result` is 1 when the request succeeded, and the
    // context's result words are its answer and its error (Op::ResultWord).
    static tier3::Status tier3_host(tier3::Context* context, const nvr::Exit& exit, const std::uint64_t* arguments,
                                    std::uint32_t count, std::uint64_t* result) {
        auto& self = tier3_self(context);
        try {
            // commit_exit's Host case.
            self.check_request(true);
            self.reject_gc_journal_epoch();
            const auto& import = self.image_.imports[exit.target];
            const auto sequence = self.sequence_++;
            // The run waits for its host, as it does between events.
            struct Waiting {
                State& state;
                Waiting(State& state, const nvr::Exit& exit) : state(state) {
                    state.pending_ = Pending{exit.target, exit.result_slot, exit.resume, exit.error_slot, exit.error_resume};
                    state.serving_in_place_ = true;
                }
                Waiting(const Waiting&) = delete;
                Waiting& operator=(const Waiting&) = delete;
                ~Waiting() {
                    state.serving_in_place_ = false;
                    state.pending_.reset();
                }
            };
            std::optional<std::uint64_t> word;
            bool success = false, answered = false;
            const bool views = self.host_views_[exit.target] != 0;
            if (views) {
                // What the views refer to is the program's or the service's
                // only until this block ends, however it ends.
                struct Views {
                    State& state;
                    ~Views() { state.clear_host_views(); }
                } const clear{self};
                if (self.view_arguments(import, {arguments, count})) {
                    {
                        const Waiting waiting(self, exit);
                        answered = self.in_place_->serve_views(exit.target, self.host_arguments_, self.host_answer_);
                    }
                    if (answered) {
                        ++self.native_counts_.host_calls;
                        ++self.native_counts_.host_views;
                        success = self.host_answer_.success;
                        word = self.view_word(exit.target, self.host_answer_);
                    }
                }
            }
            if (!answered) {
                if (self.host_kept_.empty()) self.host_kept_.resize(self.image_.imports.size());
                // Nothing would write over what an import with views left here.
                struct Release {
                    KeptHost* kept;
                    ~Release() { if (kept) *kept = {}; }
                } const release{views ? &self.host_kept_[exit.target] : nullptr};
                auto& [request, completion] = self.host_kept_[exit.target];
                request.sequence = sequence;
                request.import = exit.target;
                auto remaining = self.limits_.max_heap_cells;
                request.arguments.resize(count);
                for (std::uint32_t i = 0; i < count; ++i) {
                    self.value_to_host(request.arguments[i], arguments[i], import.parameter_types[i], remaining, 0);
                }
                {
                    struct Callbacks {
                        HostRequest& request;
                        ~Callbacks() { request.callbacks = nullptr; }
                    } const callbacks{request};
                    const Waiting waiting(self, exit);
                    self.in_place_->serve_into(request, completion);
                }
                ++self.native_counts_.host_calls;
                // complete()
                word = self.completion_word(exit.target, completion);
                success = completion.success;
            }
            self.release_host_scratch();
            if (self.finished_) return tier3::Status::Trapped;  // a process exit: the event is ready
            // Ends native code: the frame goes on where the answer sends it,
            // and the dispatcher looks again.
            const auto leave = [&] {
                auto frame = self.frames_.back();
                if (word) {
                    const auto slot = success ? exit.result_slot : exit.error_slot;
                    frame.slots[slot] = *word;
                    frame.initialized[slot] = 1;
                }
                tier3_leave(context, success ? exit.resume : exit.error_resume);
                return tier3::Status::Left;
            };
            // advance(), up to the first block after the request.
            if (self.scheduler_) {
                // A dump of tasks names the block of every frame, which this
                // frame has once native code is left.
                if (self.limits_.task_dump && self.limits_.task_dump->waiting()) {
                    const auto left = leave();
                    self.serve_dump_request();
                    self.check_request();
                    return left;
                }
            } else {
                self.serve_dump_request();
            }
            self.check_request();
            if (self.limits_.request_cancelled) {
                // The allowance counts the blocks of C, which is what was
                // flushed less K.
                const auto counted = context->flushed - std::min(context->K, context->flushed);
                const auto blocks = self.tier3_tasks_ ? tier3::packed::steps(counted) : counted;
                const auto left = self.request_check_at_ - self.steps_;
                context->allowance = left > std::numeric_limits<std::uint64_t>::max() - blocks
                                         ? std::numeric_limits<std::uint64_t>::max()
                                         : blocks + left;
            }
            self.tier3_room(*context);
            *result = success ? 1 : 0;
            context->result_words[0] = success ? word.value_or(0) : 0;
            context->result_words[1] = success ? 0 : word.value_or(0);
            if (lift::float_environment_is_default() == context->float_default) return tier3::Status::Ok;
            // The service changed the floating-point environment, which
            // decides what native code may run.
            return leave();
        } catch (const Fault& failure) {
            self.trap(failure);
            ++self.region_counts_.traps;
            ++self.native_counts_.traps;
            return tier3::Status::Trapped;
        } catch (...) {
            self.region_exception_ = std::current_exception();
            return tier3::Status::Exception;
        }
    }

    // What a state's frame level says to write into slot `i` of a frame: the
    // word when it is not unchanged, the flag when it is not. A deferred
    // float value is written canonical (Function::frame_canon).
    static void tier3_write_slot(const tier3::Function& fn, const tier3::FrameState& state, const std::uint64_t* values,
                                 std::uint64_t* slots, std::uint8_t* initialized, std::size_t i) {
        const auto& slot = state.slots[i];
        if (slot.kind == tier3::StateSlot::Kind::Value) {
            const auto v = static_cast<std::size_t>(slot.value);
            const auto format = v < fn.frame_canon.size() ? fn.frame_canon[v] : 0;
            slots[i] = format == 0 ? values[v] : tier3::canonical_nan(values[v], format);
        } else if (slot.kind == tier3::StateSlot::Kind::Const) {
            slots[i] = slot.value;
        }
        const auto& flag = state.flags[i];
        const auto before = initialized[i];
        if (flag.kind == tier3::StateFlag::Kind::One) initialized[i] = 1;
        else if (flag.kind == tier3::StateFlag::Kind::Value) initialized[i] = static_cast<std::uint8_t>(values[flag.value] & 1U);
        // A frame that native code pushed has what the stack held before in
        // the word of a slot never written. Marked initialized, such a word
        // could be a NaN that is not canonical, which tier3_clean_entry would
        // take for the slot's value. No run can tell whether this line is here:
        // it only saves tier3_admit from clearing the slot at a later entry.
        if (slot.kind == tier3::StateSlot::Kind::Dead && before == 0) slots[i] = 0;
    }

    // What the state's frame levels say to write into a frame: the slots and
    // flags that are not unchanged, and the block. Final IR lists the slots
    // it writes (FrameState::writes), and only those are visited: a frame of
    // a hundred slots often has a handful, and a service leaves native code
    // through a few such states on every request.
    static void tier3_write_level(const tier3::Function& fn, const tier3::FrameState& state, const std::uint64_t* values,
                                  std::uint64_t* slots, std::uint8_t* initialized) {
        if (state.writes_listed) {
            for (const auto i : state.writes) tier3_write_slot(fn, state, values, slots, initialized, i);
            return;
        }
        for (std::size_t i = 0; i < state.slots.size(); ++i) tier3_write_slot(fn, state, values, slots, initialized, i);
    }

    static void tier3_write_back(tier3::Context* context, const tier3::Function* fn, std::uint32_t state_id,
                                 const std::uint64_t* values) {
        auto& self = tier3_self(context);
        // The physical frame is the outermost level of the chain.
        const auto* state = &fn->states[state_id];
        while (state->caller != tier3::none) state = &fn->states[state->caller];
        auto frame = self.frames_.back();
        tier3_write_level(*fn, *state, values, frame.slots, frame.initialized);
        frame.block = state->block;
    }

    // The frames of a state, as tier 1 would have them: the physical frame
    // written, each inlined frame pushed as push_frame makes it (zero,
    // uninitialized slots, the return slot and block, `called_from` the
    // caller's program) and written, and every frame's block where tier 1
    // resumes in it (the innermost frame's: where it runs next).
    static void tier3_materialize(tier3::Context* context, const tier3::Function* fn, std::uint32_t state_id,
                                  const std::uint64_t* values) {
        auto& self = tier3_self(context);
        // The chain of states, outermost first. Inlining is rarely deep, so
        // the chain lives on the stack (deoptimizations are frequent in
        // short runs) unless it has more levels than that.
        constexpr std::size_t inline_levels = 16;
        std::array<const tier3::FrameState*, inline_levels> local;
        std::vector<const tier3::FrameState*> spilled;
        std::size_t depth = 0;
        for (auto s = state_id; s != tier3::none; s = fn->states[s].caller) ++depth;
        if (depth > inline_levels) spilled.resize(depth);
        const std::span<const tier3::FrameState*> chain(depth > inline_levels ? spilled.data() : local.data(), depth);
        {
            auto level = depth;
            for (auto s = state_id; s != tier3::none; s = fn->states[s].caller) chain[--level] = &fn->states[s];
        }
        {
            auto frame = self.frames_.back();
            tier3_write_level(*fn, *chain.front(), values, frame.slots, frame.initialized);
            frame.block = chain.front()->block;
        }
        for (std::size_t level = 1; level < chain.size(); ++level) {
            const auto& state = *chain[level];
            self.frames_.push(state.function, self.image_.functions[state.function].frame_types.size(), {},
                              state.return_slot, state.return_block);
            self.frames_.set_called_from(fn->programs[chain[level - 1]->program]);
            auto frame = self.frames_.back();
            tier3_write_level(*fn, state, values, frame.slots, frame.initialized);
            frame.block = state.block;
        }
    }

#ifdef NEURA_TEST_FRAME_HOOKS
    // The checker compares full and sparse executions using the original
    // image's continuation mask, computed independently of the native IR.
    void record_frame_replay(const tier3::Function& fn, std::uint32_t state_id) {
        ++frame_replay_events_;
        // Keep a separate sample of specializations with one native entry.
        // The interpreter-resume graph may otherwise use the entire budget.
        const bool entry_only = fn.region && fn.entries.size() == 1 && fn.region->entries.size() > 1;
        auto& sampled = entry_only ? frame_replay_entry_reports_ : frame_replay_reports_;
        if (sampled == 32) return;
        ++sampled;
        const auto& leaf = fn.states[state_id];
        std::size_t omitted = 0;
        for (auto state = state_id; state != tier3::none; state = fn.states[state].caller) {
            omitted += std::ranges::count_if(fn.states[state].slots, [](const auto& slot) {
                return slot.kind == tier3::StateSlot::Kind::Dead;
            });
        }
        frame_replay_omitted_ += omitted;
        std::ostringstream output;
        output << "frame-recovery {\"function\":" << leaf.function << ",\"block\":" << leaf.block
               << ",\"step\":" << steps_ << ",\"variant\":" << static_cast<unsigned>(fn.variant)
               << ",\"omitted\":" << omitted << ",\"frames\":[";
        std::map<std::uint32_t, tier3::detail::FrameLiveness> liveness;
        for (std::size_t i = 0; i < frames_.size(); ++i) {
            const auto& frame = frames_.header(i);
            const auto& live = liveness.try_emplace(frame.function, image_, frame.function).first->second;
            const auto size = image_.functions[frame.function].frame_types.size();
            const auto* flags = frames_.initialized(i);
            const auto* slots = frames_.slots(i);
            if (i != 0) output << ',';
            output << "{\"function\":" << frame.function << ",\"block\":" << frame.block
                   << ",\"initialized\":[";
            for (std::size_t slot = 0; slot < size; ++slot) {
                if (slot != 0) output << ',';
                output << (flags[slot] != 0 ? "true" : "false");
            }
            output << "],\"values\":[";
            std::vector<std::uint32_t> dead;
            for (std::uint32_t slot = 0; slot < size; ++slot) {
                if (slot != 0) output << ',';
                const auto masked = live.dead_scalar(frame.block, slot);
                if (masked) dead.push_back(slot);
                if (masked || flags[slot] == 0) output << "null";
                else output << slots[slot];
            }
            output << "],\"dead\":[";
            for (std::size_t slot = 0; slot < dead.size(); ++slot) {
                if (slot != 0) output << ',';
                output << dead[slot];
            }
            output << "]}";
        }
        output << "]}\n";
        std::fputs(output.str().c_str(), stderr);
    }
#endif

    // Leaves compiled code at `state_id`: its frames materialized, the
    // counters of the state in the context, the steps flushed.
    static void tier3_deoptimize(tier3::Context* context, const tier3::Function* fn, std::uint32_t state_id,
                                 tier3::Reason reason, const std::uint64_t* values) {
        auto& self = tier3_self(context);
        tier3_materialize(context, fn, state_id, values);
        const auto& leaf = fn->states[state_id];
        context->C = values[leaf.blocks];
        // A function without inline kernels leaves K as the chain's callees
        // charged it.
        if (leaf.kernel_steps != tier3::none) context->K = values[leaf.kernel_steps];
        context->next_block = leaf.block;
        context->reason = reason;
        // The activation ends, and the next entry works out its own room.
        self.tier3_count(*context);
#ifdef NEURA_TEST_FRAME_HOOKS
        if (reason == tier3::Reason::FrameReplay) {
            self.tier3_room(*context); // This one goes on.
            self.record_frame_replay(*fn, state_id);
            return;
        }
        if (reason == tier3::Reason::Kept) {
            std::fprintf(stderr, "neura: NEURA_TIER3_TEST_KEEP_CHECKS: a check that the range analysis removed fails in function %u block %u\n",
                         leaf.function, leaf.block);
            std::abort();
        }
#endif
        if ((leaf.outlined_call || leaf.outlined_target) && reason == tier3::Reason::Exits) {
            if (leaf.outlined_call) self.tier3_note_call_exit(fn->function);
            else self.tier3_note_target_exit(fn->function, *fn->programs[leaf.program], leaf.table,
                                             leaf.tag == tier3::none ? std::nullopt : std::optional(values[leaf.tag]));
        }
        if (leaf.loop_preflight) self.tier3_note_preflight_failure(fn->function, {leaf.function, leaf.block, leaf.input_preflight});
        if (leaf.start_guard) self.tier3_note_preflight_failure(fn->function, {leaf.function, leaf.block, false, true});
    }

    static void tier3_leave(tier3::Context* context, std::uint32_t block) {
        auto& self = tier3_self(context);
        self.frames_.back().block = block;
        context->next_block = block;
        self.tier3_flush(*context);
    }

    // commit_exit's Call, after the commit and the caller's block: the step
    // is added to the run's, the callee's frame pushed, whose fault (the frame
    // limit) is the run's trap.
    static tier3::Status tier3_call(tier3::Context* context, const nvr::Exit* exit, std::uint32_t callee,
                                    const std::uint64_t* arguments, std::uint32_t count,
                                    const tier2::Region* caller) {
        auto& self = tier3_self(context);
        self.tier3_flush(*context);
        self.tier3_copy_arguments(arguments, count);
        try {
            self.push_frame(callee, self.region_arguments_, exit->result_slot, exit->resume);
        } catch (const Fault& failure) {
            // The call polls after its push: the poll that came with the
            // block's step is not made (poll() at the quantum starts at 0).
            if (exit->poll && self.tier3_tasks_) {
                auto& polls = self.scheduler_->polls;
                polls = (polls != 0 ? polls : std::max<std::uint64_t>(1, self.limits_.task_quantum)) - 1;
            }
            self.trap(failure);
            ++self.region_counts_.traps;
            ++self.native_counts_.traps;
            return tier3::Status::Trapped;
        }
        self.frames_.set_called_from(caller);
        ++self.region_counts_.calls;
        return tier3::Status::Ok;
    }

    // The native code a call enters: the callee's program has its native
    // code, run_program's conditions for entering a callee hold (its early
    // reads are parameters, which fit their types, and the floating-point
    // environment suits it), and there is room for its frames. The run's
    // first call of a function takes the program every run of the image
    // shares, as the dispatcher does (tier3_final_code): a run that calls
    // most functions once, as a request does, would otherwise leave native
    // code at each of its calls. A function whose program can still be formed
    // again is left to the dispatcher, whose plans count the arrivals.
    static const tier3::Program* tier3_callee_code(tier3::Context* context, std::uint32_t callee) {
        auto& self = tier3_self(context);
        if (callee >= self.function_programs_.size()) return nullptr;
        if (self.function_programs_[callee] == nullptr) {
            const auto* shared = self.tier_->final_program(callee);
            if (shared == nullptr) return nullptr;
            self.use_program(callee, *shared);
        }
        const auto* program = self.function_programs_[callee];
        if (program == nullptr || (program->uses_float && !context->float_default) || program->entries.empty() ||
            program->entries.front().block != 0) {
            return nullptr;
        }
        const auto frame = self.frames_.back();
        for (const auto slot : program->entries.front().reads) {
            if (slot >= program->parameter_count) return nullptr;
        }
        for (std::uint32_t slot = 0; slot < program->parameter_count; ++slot) {
            const auto width = program->slot_widths[slot];
            if (width < 64 && (frame.slots[slot] >> width) != 0) return nullptr;
        }
        const auto* published = self.tier3_code(*program, false);
        if (published == nullptr) return nullptr;
        // The dispatcher makes the code of an entry (tier3_admit): it does not
        // run on what a chain of native calls has left of the machine stack.
        if (published->starts_apart() && published->start.load(std::memory_order_acquire) != tier3::Program::Start::Made) {
            return nullptr;
        }
        const auto& code = published->for_entry(0);
        if (self.frames_.size() + code.ir.max_inline_depth > self.limits_.max_frames) return nullptr;
        if (code.ir.uses_float && !context->float_default) return nullptr;
        if (!tier3_clean_entry(code.ir, 0, frame.slots, frame.initialized)) return nullptr;
        return &code;
    }

    // Widen: the reference store of an element, which widens the storage
    // first when the value does not fit it. The IR's bounds check runs
    // before it (V10); the helper checks again, because Heap::set_element
    // writes at `index` unchecked and this is the one place native code hands
    // the heap an index (docs/design/MemorySafety031.md, gap 3). A failure
    // here is a fault of tier 3, not of the program: the run ends with it.
    static tier3::Status tier3_set_element(tier3::Context* context, std::uint64_t handle, std::uint64_t index,
                                           std::uint64_t bits) {
        auto& self = tier3_self(context);
        try {
            const auto item = self.heap_.find(handle);
            if (!item || (self.heap_.kind(item) != EntryKind::Array && self.heap_.kind(item) != EntryKind::List) ||
                index >= self.heap_.length(item)) {
                throw std::logic_error("tier 3 widened element " + std::to_string(index) + " of handle " +
                                       std::to_string(handle) + ", which no bounds check covered");
            }
            self.heap_.set_element(item, static_cast<std::size_t>(index), bits);
            return tier3::Status::Ok;
        } catch (...) {
            self.region_exception_ = std::current_exception();
            return tier3::Status::Exception;
        }
    }

    // NEURA_TIER3_VERIFY=1, after an inline allocation or append: the heap's
    // own consistency (Heap::check) and the executor's accounting.
    static void tier3_check_heap(tier3::Context* context) {
        auto& self = tier3_self(context);
        auto problem = self.heap_.check();
        if (problem.empty() && self.next_collection_ > self.limits_.max_heap_cells) problem = "the collection threshold above the limit";
        if (problem.empty() && self.heap_.last_handle() > self.limits_.max_handles) problem = "a handle above the handle limit";
        if (problem.empty()) return;
        std::fprintf(stderr, "neura: NEURA_TIER3_VERIFY: the heap is not consistent after an inline allocation or append: %s\n",
                     problem.c_str());
        std::abort();
    }

    static void tier3_native_check_peak(tier3::Context* context) {
        tier3_self(context).check_peak();
        std::fputs("neura: NEURA_TIER3_VERIFY: machine code found a peak of live cells that the executor does not\n", stderr);
        std::abort();
    }

    static std::uint64_t tier3_native_set_element(tier3::Context* context, std::uint64_t handle, std::uint64_t index,
                                                  std::uint64_t bits) {
        tier3_native_status(context, tier3_native_of(tier3_set_element(context, handle, index, bits)));
        return 0;
    }

    // An allocation's or append's slow path inside inlined code (design 3.6):
    // the state's frames as tier 1 has them at the block's commit, the
    // helper under R3, its result in the innermost frame, which goes on at
    // the exit's resume block outside native code.
    static tier3::Status tier3_inlined_helper(tier3::Context* context, const tier3::Function* fn, std::uint32_t state,
                                              const std::uint64_t* values, const nvr::Exit* exit,
                                              const std::uint64_t* arguments, std::uint32_t count, std::uint64_t* result) {
        auto& self = tier3_self(context);
        tier3_materialize(context, fn, state, values);
        if (const auto& leaf = fn->states[state]; leaf.kernel_steps != tier3::none) {
            context->K = values[leaf.kernel_steps];
        }
        const auto status = tier3_helper(context, exit, arguments, count, result);
        if (status != tier3::Status::Ok) return status;
        auto frame = self.frames_.back();
        if (exit->result_slot != nvr::absent) {
            frame.slots[exit->result_slot] = *result;
            frame.initialized[exit->result_slot] = 1;
        }
        frame.block = exit->resume;
        context->next_block = exit->resume;
        return tier3::Status::Ok;
    }

    static std::uint64_t tier3_native_inlined_helper(tier3::Context* context, std::uint32_t exit, const std::uint64_t* arguments,
                                                     std::uint32_t count, std::uint32_t state) {
        std::uint64_t result = 0;
        try {
            const auto& ir = context->program->ir;
            context->region = ir.region;
            tier3_native_status(context, tier3_native_of(tier3_inlined_helper(context, &ir, state, context->values,
                                                                                ir.exits[exit], arguments, count, &result)));
        } catch (...) {
            tier3_native_exception(context);
        }
        return result;
    }

    static std::uint64_t tier3_native_grow_list(tier3::Context* context, void* entry) {
        try {
            tier3_self(context).heap_.grow_list_entry(entry);
            tier3_native_status(context, tier3::NativeStatus::Ok);
        } catch (...) {
            tier3_native_exception(context);
        }
        return 0;
    }

    static std::uint64_t tier3_native_try_grow_list(tier3::Context* context, void* entry) noexcept {
        if (!tier3_self(context).heap_.try_grow_list_entry(entry)) return 0;
        ++context->fast_growths;
        return 1;
    }

    static std::uint64_t tier3_native_grow_run(tier3::Context* context, void* entry, std::uint64_t bytes,
                                               std::uint64_t spec) {
        try {
            tier3_self(context).heap_.grow_list_entry_for_run(entry, static_cast<std::size_t>(bytes),
                                                              static_cast<std::size_t>(tier3::run_singles(spec, bytes)));
            tier3_native_status(context, tier3::NativeStatus::Ok);
        } catch (...) {
            tier3_native_exception(context);
        }
        return 0;
    }

    static std::uint64_t tier3_native_fast_op(tier3::Context* context, std::uint64_t spec,
                                              const std::uint64_t* arguments, std::uint32_t count) noexcept {
        if (context->fast_allocation == 0) return 0;
        auto& self = tier3_self(context);
#ifndef NEURA_WASM_RUNTIME
        if (self.concurrent_object_probe_ || self.rolling_final_) return 0;
#endif
        if (self.heap_.last_handle() >= context->max_handles) return 0;
        const auto live = *context->live_cells;
        const auto next = *context->next_collection;
        if (live > next) return 0;
        const auto room = next - live;
        const auto kind = static_cast<tier3::FastOpKind>(spec & 0xFFU);
        const auto result_type = static_cast<std::uint32_t>((spec >> 8) & 0xFFFFFFFFU);
        const auto extra = spec >> 40;
        const auto finish = [&](std::uint64_t handle, std::uint64_t cells) -> std::uint64_t {
            if (handle == 0) return 0;
            const auto updated = live + cells;
            *context->live_cells = updated;
            if (updated > *context->peak_cells) *context->peak_cells = updated;
            ++context->fast_allocations;
            return handle;
        };
        switch (kind) {
        // Native code and the interpreter of the IR do it themselves or go to the helper.
        case tier3::FastOpKind::RemoveLast: return 0;
        case tier3::FastOpKind::TextSlice: {
            if (count != 3) return 0;
            const auto ref = self.heap_.find(arguments[0]);
            if (!ref || self.heap_.kind(ref) != EntryKind::Text) return 0;
            const auto src = self.heap_.text(ref);
            const auto start = arguments[1];
            const auto end = arguments[2];
            if (start > end || end > src.size()) return 0;
            if ((start < src.size() && (static_cast<unsigned char>(src[start]) & 0xC0U) == 0x80U) ||
                (end < src.size() && (static_cast<unsigned char>(src[end]) & 0xC0U) == 0x80U)) {
                return 0;
            }
            const auto len = static_cast<std::size_t>(end - start);
            const auto cells = Heap::text_cells(len);
            if (cells > room) return 0;
            unsigned char* out = nullptr;
            const auto h = self.heap_.try_fast_create_text(EntryKind::Text, result_type, len, out);
            if (h == 0) return 0;
            if (len != 0) std::memcpy(out, src.data() + start, len);
            return finish(h, cells);
        }
        case tier3::FastOpKind::IntText: {
            if (count != 1) return 0;
            const auto arg_kind = extra & 0xFFU;
            const auto width = static_cast<unsigned>((extra >> 8) & 0xFFU);
            const auto bits = arguments[0];
            char buf[24];
            const char* ptr = buf;
            std::size_t len = 0;
            if (arg_kind == 0) {
                if (bits != 0) {
                    ptr = "true";
                    len = 4;
                } else {
                    ptr = "false";
                    len = 5;
                }
            } else {
                static constexpr char digits200[] =
                    "0001020304050607080910111213141516171819"
                    "2021222324252627282930313233343536373839"
                    "4041424344454647484950515253545556575859"
                    "6061626364656667686970717273747576777879"
                    "8081828384858687888990919293949596979899";
                bool neg = false;
                std::uint64_t v = bits;
                if (arg_kind == 2 && width > 0 && width <= 64 && ((bits >> (width - 1)) & 1U) != 0) {
                    neg = true;
                    v = width == 64 ? (std::uint64_t{0} - bits) : ((std::uint64_t{1} << width) - bits);
                }
                char* p = buf + sizeof(buf);
                while (v >= 100) {
                    const auto q = v / 100;
                    const auto r = static_cast<std::size_t>(v - q * 100) * 2;
                    v = q;
                    *--p = digits200[r + 1];
                    *--p = digits200[r];
                }
                if (v >= 10) {
                    const auto r = static_cast<std::size_t>(v) * 2;
                    *--p = digits200[r + 1];
                    *--p = digits200[r];
                } else {
                    *--p = static_cast<char>('0' + v);
                }
                if (neg) *--p = '-';
                ptr = p;
                len = static_cast<std::size_t>((buf + sizeof(buf)) - p);
            }
            const auto cells = Heap::text_cells(len);
            if (cells > room) return 0;
            unsigned char* out = nullptr;
            const auto h = self.heap_.try_fast_create_text(EntryKind::Text, result_type, len, out);
            if (h == 0) return 0;
            std::memcpy(out, ptr, len);
            return finish(h, cells);
        }
        case tier3::FastOpKind::ConcatText: {
            if (count < 2 || count > tier3::max_fast_concat) return 0;
            // Not initialized: most joins that come here have few pieces.
            const char* data[tier3::max_fast_concat];
            std::size_t sizes[tier3::max_fast_concat];
            std::uint64_t total = 0;
            for (std::uint32_t i = 0; i < count; ++i) {
                const auto ref = self.heap_.find(arguments[i]);
                if (!ref || self.heap_.kind(ref) != EntryKind::Text) return 0;
                const auto part = self.heap_.text(ref);
                data[i] = part.data();
                sizes[i] = part.size();
                total += part.size();
                if (total > max_text_bytes) return 0;
            }
            const auto len = static_cast<std::size_t>(total);
            const auto cells = Heap::text_cells(len);
            if (cells > room) return 0;
            unsigned char* out = nullptr;
            const auto h = self.heap_.try_fast_create_text(EntryKind::Text, result_type, len, out);
            if (h == 0) return 0;
            std::size_t at = 0;
            for (std::uint32_t i = 0; i < count; ++i) {
                if (sizes[i] != 0) {
                    std::memcpy(out + at, data[i], sizes[i]);
                    at += sizes[i];
                }
            }
            return finish(h, cells);
        }
        case tier3::FastOpKind::AllocCollection: {
            if (room < 1ULL + count) return 0;
            const auto entry_kind = (extra & 1U) != 0 ? EntryKind::List : EntryKind::Array;
            const auto width = static_cast<ElementWidth>((extra >> 1) & 0xFU);
            const auto h = self.heap_.try_fast_create_collection(entry_kind, result_type, width, {arguments, count});
            return finish(h, 1ULL + count);
        }
        case tier3::FastOpKind::TextFromUtf8: {
            if (count != 1 || context->max_handles - self.heap_.last_handle() < 2) return 0;
            const auto ref = self.heap_.find(arguments[0]);
            if (!ref || self.heap_.type(ref) != extra ||
                (self.heap_.kind(ref) != EntryKind::Array && self.heap_.kind(ref) != EntryKind::List)) return 0;
            const auto view = self.heap_.elements(ref);
            if (view.width != ElementWidth::W1 || view.length > Heap::allocator_largest()) return 0;
            std::string_view bytes(static_cast<const char*>(view.data), view.length);
            bool ascii = true;
            {
                const auto* raw = static_cast<const unsigned char*>(view.data);
                std::size_t i = 0;
                for (; i + 8 <= view.length; i += 8) {
                    std::uint64_t w = 0;
                    std::memcpy(&w, raw + i, 8);
                    if ((w & 0x8080808080808080ULL) != 0) {
                        ascii = false;
                        break;
                    }
                }
                if (ascii) {
                    for (; i < view.length; ++i) {
                        if ((raw[i] & 0x80U) != 0) {
                            ascii = false;
                            break;
                        }
                    }
                }
            }
            const bool valid = ascii || nvr::valid_utf8(bytes);
            if (!valid) bytes = {};
            const auto cells = Heap::text_cells(bytes.size()) + Heap::object_cells(2);
            if (cells > room) return 0;
            const auto text_type = self.image_.layouts[result_type].fields[1];
            const auto h = self.heap_.try_fast_utf8_result(result_type, text_type, bytes, valid);
            if (h) ++context->fast_allocations; // finish counts the other handle.
            return finish(h, cells);
        }
        case tier3::FastOpKind::KernelText: {
            const auto h = self.tier3_text_kernel(*context, static_cast<std::uint32_t>(extra & 0xFFU),
                                                  static_cast<std::uint32_t>(extra >> 8), result_type, {arguments, count}, room);
            return h.first == 0 ? 0 : finish(h.first, h.second);
        }
        case tier3::FastOpKind::ConstructText: {
            if (count != 1) return 0;
            const auto ref = self.heap_.find(arguments[0]);
            const auto is_text = (extra & 1U) != 0;
            const auto expected_kind = (extra & 2U) != 0 ? EntryKind::List : EntryKind::Array;
            const auto expected_type = static_cast<std::uint32_t>(extra >> 4);
            if (!ref || self.heap_.kind(ref) != expected_kind || self.heap_.type(ref) != expected_type) return 0;
            const auto view = self.heap_.elements(ref);
            if (view.width != ElementWidth::W1) return 0;
            const auto len = view.length;
            if (is_text) {
                const auto* bytes = static_cast<const unsigned char*>(view.data);
                std::size_t i = 0;
                bool ascii = true;
                for (; i + 8 <= len; i += 8) {
                    std::uint64_t w = 0;
                    std::memcpy(&w, bytes + i, 8);
                    if ((w & 0x8080808080808080ULL) != 0) {
                        ascii = false;
                        break;
                    }
                }
                if (ascii) {
                    for (; i < len; ++i) {
                        if ((bytes[i] & 0x80U) != 0) {
                            ascii = false;
                            break;
                        }
                    }
                }
                if (!ascii && !nvr::valid_utf8(std::string_view(reinterpret_cast<const char*>(bytes), len))) return 0;
            }
            const auto cells = Heap::text_cells(len);
            if (cells > room) return 0;
            unsigned char* out = nullptr;
            const auto h =
                self.heap_.try_fast_create_text(is_text ? EntryKind::Text : EntryKind::Bytes, result_type, len, out);
            if (h == 0) return 0;
            if (len != 0) std::memcpy(out, view.data, len);
            return finish(h, cells);
        }
        }
        return 0;
    }

    // FastOpKind::KernelText: the whole of run_kernel for a kernel that
    // reads its arguments and writes one text or byte list, the entries of the
    // result in at most `cells_left` cells; the handle and the cells, or 0 and
    // nothing changed.
    std::pair<std::uint64_t, std::uint64_t> tier3_text_kernel(tier3::Context& context, std::uint32_t index,
                                                              std::uint32_t bytes_type, std::uint32_t result_type,
                                                              std::span<const std::uint64_t> args,
                                                              std::uint64_t cells_left) noexcept {
        constexpr std::pair<std::uint64_t, std::uint64_t> declined{0, 0};
        constexpr std::size_t short_text = 2048;
        // The first call goes to the helper, which makes the plan.
        if (index >= kernel_plans_.size() || !kernel_plans_[index].binding) return declined;
        // What charge_kernel_steps does besides adding the steps.
        if (!frames_.budgets.empty() || limits_.profile || scoped_step_budgets_ || scoped_app_escrow_) return declined;
#ifndef NEURA_WASM_RUNTIME
        if (overlapping_escrows_) return declined;
#endif
        const auto& plan = kernel_plans_[index];
        if (!plan.direct || kernel_scratch_.general_only || args.size() != plan.argument_count) return declined;
        const auto& info = *plan.binding->info;
        struct alignas(8) Cell {
            unsigned char bytes[sizeof(neura_bytes)];
        };
        Cell cells[detail::max_kernel_params];
        void* pointers[detail::max_kernel_params];
        std::uint64_t values[detail::max_kernel_params];
        std::uint64_t views = 0;
        for (std::size_t a = 0; a < args.size(); ++a) {
            const auto [p, width, kind, written] = plan.arguments[a];
            auto* cell = cells[p].bytes;
            pointers[p] = cell;
            if (width == 0) {
                values[p] = detail::formula_scalar(kind, args[a]);
                detail::store_scalar(kind, args[a], cell);
                continue;
            }
            const auto ref = heap_.find(args[a]);
            if (!ref) return declined;
            if (kind == kernels::Kind::Text ? heap_.kind(ref) != EntryKind::Text : heap_.type(ref) != bytes_type) return declined;
            const auto view = heap_.elements(ref);
            if (view.width != ElementWidth::W1) return declined;
            ::new (static_cast<void*>(cell)) neura_bytes{static_cast<const std::uint8_t*>(view.data), view.length};
            values[p] = view.length;
            ++views;
        }
        values[plan.value_param] = 0;
        // Where the longest result does not fit, the helper decides before the
        // kernel has run. A longer text goes through the buffer that the
        // helper keeps for this parameter, once a call there made it large
        // enough.
        std::uint8_t local[short_text];
        std::uint8_t* buffer = local;
        const bool text = plan.binding->value_kind == kernels::Kind::OutText;
        const bool outcome = plan.field_count != 0;
        const auto result_cells = [&](std::uint64_t length) {
            return Heap::collection_cells(length) + (outcome ? Heap::object_cells(plan.field_count) : 0);
        };
        const auto capacity = plan.capacity(values);
        if (capacity >= cells_left || result_cells(capacity) > cells_left) return declined;
        if (outcome && (context.max_handles - heap_.last_handle() < 2 || capacity > Heap::allocator_largest())) return declined;
        if (capacity > short_text) {
            if (plan.value_param >= kernel_scratch_.buffers.size()) return declined;
            auto& kept = kernel_scratch_.buffers[plan.value_param];
            if (kept.size() < capacity) return declined;
            buffer = reinterpret_cast<std::uint8_t*>(kept.data());
        }
        const auto cost = info.cost.compute(values);
        if (tier3_tasks_) {
            if (cost >= tier3::packed::kernel_steps || !tier3::packed::fits(context.C + cost, context.room)) return declined;
        } else if (context.C > context.room || cost > context.room - context.C) {
            return declined;
        }
        neura_out_text out{buffer, 0, capacity};
        void* place = &out;
        pointers[plan.value_param] = &place;
        std::uint64_t offset = 0;
        void* offset_place = &offset;
        if (plan.error_param != detail::KernelPlan::none) pointers[plan.error_param] = &offset_place;
        alignas(8) unsigned char returned[8]{};
        info.thunk(pointers, returned);
        neura_status status = NEURA_OK;
        std::memcpy(&status, returned, sizeof status);
        const bool error = status != NEURA_OK;
        if (error ? !outcome || !detail::kernel_error(status) : out.len > capacity) return declined;
        const auto length = error ? 0 : static_cast<std::size_t>(out.len);
        const auto made = result_cells(length);
        const std::string_view bytes(reinterpret_cast<const char*>(buffer), length);
        std::uint64_t handle = 0;
        if (outcome) {
            handle = heap_.try_fast_byte_list_outcome(plan.layout, plan.value_type, bytes, static_cast<std::uint64_t>(status),
                                                      error ? offset : 0);
            if (handle == 0) return declined;
            ++context.fast_allocations;  // The caller counts the other handle.
        } else if (!text) {
            handle = heap_.try_fast_create_byte_list(result_type, bytes);
        } else {
            if (length > max_text_bytes || !nvr::valid_utf8(bytes)) return declined;
            unsigned char* to = nullptr;
            handle = heap_.try_fast_create_text(EntryKind::Text, result_type, length, to);
            if (handle != 0) std::memcpy(to, buffer, length);
        }
        if (handle == 0) {
            try {
                handle = text ? heap_.create_text(EntryKind::Text, result_type, bytes)
                              : heap_.create_byte_collection(EntryKind::List, result_type, bytes);
            } catch (const std::bad_alloc&) {
                return declined;
            }
        }
        steps_ += cost;
        context.room -= cost;
        tier_steps_.kernel += cost;
        kernel_scratch_.views_in_place += views;
        ++kernel_scratch_.direct_calls;
        return {handle, made};
    }

    // Context::HeapFunctions::region_op: what state() does for the operation,
    // for the running task's innermost region and frame.
    static std::uint64_t tier3_native_region_op(tier3::Context* context, std::uint32_t index,
                                                const std::uint64_t* arguments, std::uint32_t count,
                                                const std::uint64_t* frame) noexcept {
        if (context->fast_allocation == 0) return 0;
        auto& self = tier3_self(context);
#ifndef NEURA_WASM_RUNTIME
        if (self.concurrent_object_probe_ || self.rolling_final_ || self.gc_journal_) return 0;
#endif
        const auto& exit = *context->program->ir.exits[index];
        auto& regions = self.frames_.regions;
        // The frames of the task: a native frame links to its caller's slots.
        const auto depth = [&]() -> std::size_t {
            auto size = self.frames_.size();
            const auto limit = size + 8;
            for (; frame != context->slots; ++size) {
                if (size == limit) return 0;
                frame = reinterpret_cast<const std::uint64_t*>(frame[-2]);
            }
            return size;
        };
        if (exit.operation == nvr::StateOp::EnterRegion) {
            const auto at = depth();
            if (at == 0 || self.spare_regions_ == 0 || regions.size() == regions.capacity() ||
                self.region_serial_ == nvr::static_region_token - 1) {
                return 0;
            }
            regions.push_back({++self.region_serial_, at, std::move(self.spare_region_handles_[--self.spare_regions_])});
            ++self.native_counts_.fast_regions;
            return self.region_serial_;
        }
        if (regions.empty() || regions.back().token != arguments[0]) return 0;
        auto& region = regions.back();
        auto& handles = region.handles;
        if (exit.operation == nvr::StateOp::ReleaseRegion) {
            if (region.depth != depth() || !self.released_handles_.has_room(handles.size())) return 0;
            self.release_region_entries(handles);
            self.keep_region_handles(std::move(handles));
            regions.pop_back();
            ++self.native_counts_.fast_regions;
            return 1;
        }
        if (self.heap_.last_handle() >= self.limits_.max_handles || handles.size() == handles.capacity()) return 0;
        const bool object = exit.operation == nvr::StateOp::RegionObject;
        const auto fields = object ? self.image_.layouts[exit.immediate].fields.size() : std::size_t{count} - 1;
        const auto cells = object ? Heap::object_cells(fields) : fields + 1;
        if (cells > self.limits_.max_stack_cells || self.live_stack_cells_ > self.limits_.max_stack_cells - cells) return 0;
        std::uint64_t handle = 0;
        if (object) {
            handle = self.heap_.try_fast_create_object(exit.immediate, fields);
        } else if (self.type(exit.immediate).kind == nvr::TypeKind::Array) {
            handle = self.heap_.try_fast_create_array(exit.immediate, self.collection_width(exit.immediate),
                                                      {arguments + 1, fields});
        }
        if (handle == 0) return 0;
        self.adopt(handles, handle);
        self.record_stack_cells(cells);
        ++self.native_counts_.fast_regions;
        return handle;
    }

    static void tier3_native_check_heap(tier3::Context* context) {
        tier3_check_heap(context);
        tier3_native_status(context, tier3::NativeStatus::Ok);
    }

    // What native code reads and writes of the heap, the globals and the
    // cell accounting (tier3::Context). Inline allocation is off when the
    // pool is not in use, a fleet shares the cell count, or a heap log
    // records writes.
    void tier3_publish(tier3::Context& context, bool float_default) {
        if (tier3_cells_.size() != image_.functions.size()) tier3_cells_.assign(image_.functions.size(), {});
        // A host boundary can change the environment between native chains.
        // Drop floating-point entries before a nondefault chain can use them.
        // Its enter helper will refuse to cache them again in that environment.
        if (context.float_default && !float_default) {
            for (auto& cell : tier3_cells_) {
                if (cell.program && (cell.region->uses_float || cell.program->ir.uses_float)) cell = {};
            }
        }
        context.float_default = float_default;
        context.callee_cells = tier3_cells_.data();
        heap_.prepare_native_handles();
#ifdef NEURA_TEST_FRAME_HOOKS
        if (const auto from = tier3::handles_from().load(); heap_.native_allocator()->last < from) heap_.native_allocator()->last = from;
#endif
        context.handle_table = heap_.handle_table();
        context.flat_handles = heap_.handle_table()->flat;
        context.flat_capacity = heap_.mapped_handles();
        context.allocator = heap_.native_allocator();
        context.globals = globals_.data();
        context.global_initialized = global_initialized_.data();
        context.live_cells = &live_cells_;
        context.next_collection = concurrent_gc_ ? &gc_native_limit_ : &next_collection_;
        context.gc_sequence_write = concurrent_gc_ ? concurrent_gc_->sequence_barrier() : nullptr;
        context.old_gen_dirty = heap_.old_gen_dirty_ptr();
        context.peak_cells = &peak_cells_;
        context.most_cells = &most_cells_;
        context.max_handles = limits_.max_handles;
        context.fast_allocation = Heap::native_allocation() && fleet_heap_ == nullptr && heap_log_ == nullptr;
        context.fast_allocations = 0;
        context.text_counters = heap_.native_text_counters();
        context.fast_appends = 0;
        context.fast_growths = 0;
        if (host_ready_.size() != image_.imports.size()) host_ready_.assign(image_.imports.size(), 0);
        context.host_ready = host_ready_.data();
        context.cell_entries = 0;
        context.native_calls = 0;
        context.heap_functions = {&State::tier3_native_set_element, &State::tier3_native_check_heap,
                                  &State::tier3_native_inlined_helper, &State::tier3_native_grow_list,
                                  &State::tier3_native_grow_run, &State::tier3_native_fast_op,
                                  &State::tier3_native_renew_room, &State::tier3_native_check_peak,
                                  &State::tier3_native_region_op, &State::tier3_native_try_grow_list};
    }

    // The statistics of the inline allocations and appends of an activation.
    void tier3_count_fast(const tier3::Context& context) {
        native_counts_.fast_allocations += context.fast_allocations;
        native_counts_.fast_appends += context.fast_appends;
        native_counts_.fast_growths += context.fast_growths;
        native_counts_.cell_entries += context.cell_entries;
        native_counts_.native_calls += context.native_calls;
    }

    // Whether a return of the one frame left ends the run here, not at tier 1:
    // it is the run's own (a task's return is a scheduling point), and
    // nothing is open that return_from_frame would refuse.
    bool tier3_ends_run() {
        return !tier_check_ && !frames_.header(0).boundary && frames_.hooks.empty() &&
               (!tier3_tasks_ || (scheduler_->current == 0 && current_task().scopes.empty()));
    }

    // The run's last return: the block's step, then what finish_tier_step
    // does with it. The run is finished, so the activation ends as at a trap.
    tier3::Status tier3_finish(tier3::Context& context, std::uint64_t value, std::uint64_t blocks) {
        context.C = blocks + 1;
        tier3_count(context);
        ++native_counts_.finished;
        set_finished(*return_from_frame({&value, 1}));
        return tier3::Status::Trapped;
    }

    // commit_exit's Return: the run's own last one (tier3_finish), or one of
    // a frame that is neither the last nor a callback's (anything else is
    // tier 1's: a Fault here). `blocks` is the count before the return
    // block's step.
    static tier3::Status tier3_return(tier3::Context* context, std::uint64_t value, bool, std::uint64_t blocks,
                                      std::uint32_t words) {
        auto& self = tier3_self(context);
        const auto depth = self.frames_.size();
        if (depth == 1 && self.tier3_ends_run()) return self.tier3_finish(*context, value, blocks);
        if (depth < 2 || self.frames_.header(depth - 1).boundary) return tier3::Status::Fault;
        // Tier 1 validates a frame that returns with a class hook event open.
        if (!self.frames_.hooks.empty() && self.frames_.hooks.back().depth >= depth) return tier3::Status::Fault;
        // And one that returns with a task scope open.
        if (self.tier3_tasks_) {
            const auto& scopes = self.current_task().scopes;
            if (!scopes.empty() && scopes.back().frame_depth == depth) return tier3::Status::Fault;
        }
        context->C = blocks + 1;
        self.tier3_flush(*context);
        const auto header = self.frames_.header(depth - 1);
        if (self.tier3_tasks_) self.remove_live_cells(self.frame_cells(header.function));
        // The storage regions the frame entered and did not release (NVR
        // 1.7), as commit_exit's Return releases them. Native code pops a
        // frame in place only for a function whose returns find none of them
        // open (tier3::Function::returns_open), so every other comes here.
        if (!self.frames_.regions.empty()) self.release_regions_from(self.frames_, depth);
        self.frames_.pop_back();
        auto caller = self.frames_.back();
        if (header.return_slot != nvr::absent) {
            caller.slots[header.return_slot] = value;
            caller.initialized[header.return_slot] = 1;
            // The words after the first of a multi-word function (NVR 1.7),
            // which the Return left in the context.
            for (std::uint32_t word = 0; word < words; ++word) {
                caller.slots[header.return_slot + 1 + word] = context->result_words[word];
                caller.initialized[header.return_slot + 1 + word] = 1;
            }
        }
        caller.block = header.return_block;
        context->next_block = header.return_block;
        ++self.region_counts_.returns;
        return tier3::Status::Ok;
    }

    // --- The helpers of machine code (tier3::NativeHelpers) -------------------
    //
    // Each does what the IR interpreter does through the helper of the same
    // name above, for the running activation's program (context->program),
    // then reports a NativeStatus and leaves the context describing the
    // innermost frame, which native code reloads. None lets an exception
    // through native code: one other than a Fault is kept for the executor.

    static void tier3_native_frame(tier3::Context* context) {
        auto& frames = tier3_self(context).frames_;
        auto frame = frames.back();
        context->slots = frame.slots;
        context->flags = frame.initialized;
        context->block = &frame.block;
        const auto* record = frames.record();
        context->flag_bias = reinterpret_cast<std::intptr_t>(record->initialized) -
                             static_cast<std::intptr_t>(reinterpret_cast<std::uintptr_t>(record->slots) >> 3);
        context->slot_end = record->slots + record->slot_capacity;
    }

    // The frame that called the native frame `f`, which is not on the frame
    // stack yet. Each frame is past its caller's in the arena.
    static std::uint64_t* tier3_native_caller(const tier3::Context* context, const std::uint64_t* f) noexcept {
        auto* caller = reinterpret_cast<std::uint64_t*>(f[-2]);
        if (caller >= f || caller < context->slots) {
            std::fprintf(stderr, "neura: internal error: tier 3: a broken native frame link\n");
            std::abort();
        }
        return caller;
    }

    // tier3::Context::count_frames. The asking frame and those 1, 2, 4, 8
    // and so on before it keep their numbers (tier3_counted_, by address): a
    // chain that comes back to count again after it lost n frames passes
    // about n of the old ones.
    static std::uint64_t tier3_native_count(tier3::Context* context) noexcept {
        if (util::stack_bounds::here() < context->stack_floor) return 0;
        auto& counted = tier3_self(context).tier3_counted_;
        std::array<std::uint64_t*, 64> kept;
        std::size_t keeps = 0;
        std::uint64_t passed = 0;
        auto* f = context->native_frame;
        std::uint64_t number = 0;
        for (;; f = tier3_native_caller(context, f), ++passed) {
            // What is past a frame of the chain has returned.
            while (!counted.empty() && counted.back().frame > f) counted.pop_back();
            if (f == context->slots) {
                number = context->frames->size + passed;
                break;
            }
            if (!counted.empty() && counted.back().frame == f) {
                if (f[-1] == reinterpret_cast<std::uint64_t>(&counted.back().link)) {
                    number = counted.back().number + passed;
                    break;
                }
                counted.pop_back();
            }
            if ((passed & (passed - 1)) == 0) kept[keeps++] = f;
        }
        while (keeps-- > 0) {
            auto* frame = kept[keeps];
            const auto before = keeps == 0 ? 0 : std::uint64_t{1} << (keeps - 1);
            counted.push_back({*reinterpret_cast<const tier3::NativeLink*>(frame[-1]), frame, number - before});
            frame[-1] = reinterpret_cast<std::uint64_t>(&counted.back().link);
        }
        context->call_room = tier3::call_room(context->max_frames, number + 1);
        return context->call_room;
    }

    // Writes the native frames past the innermost frame of the stack
    // (tier3::Context::native_frame) to it, innermost first: each one's
    // header from its link, with the block it had when it called the next one.
    // The innermost one's block is the one its code last wrote, through the
    // context's block, which is the stack's innermost header's. A failure here
    // is the machine's, not the program's.
    static void tier3_native_sync(tier3::Context* context) noexcept {
        auto* const top = context->native_frame;
        if (top == context->slots) return;
        const auto link_of = [](const std::uint64_t* f) -> const tier3::NativeLink& {
            return *reinterpret_cast<const tier3::NativeLink*>(f[-1]);
        };
        const auto require = [](bool holds, const char* broken) {
            if (holds) return;
            std::fprintf(stderr, "neura: internal error: tier 3: %s\n", broken);
            std::abort();
        };
        std::size_t count = 0;
        for (auto* f = top; f != context->slots; f = tier3_native_caller(context, f)) ++count;
        auto& frames = tier3_self(context).frames_;
        // Read before the headers can move.
        auto block = *context->block;
        frames.reserve_native(count);
        const auto* record = frames.record();
        // No frame may reach into the one inside it, the innermost one past
        // the arena, or the outermost one start inside the stack's frames.
        auto limit = record->slot_capacity;
        const auto slot_size = static_cast<std::size_t>(top - record->slots) + link_of(top).slots;
        auto ahead = count;
        for (auto* f = top; f != context->slots; f = tier3_native_caller(context, f)) {
            const auto& link = link_of(f);
            const auto base = static_cast<std::size_t>(f - record->slots);
            require(base + link.slots <= limit, "a native frame outside its place in the slot arena");
            frames.set_native(ahead--, link, base, block);
            block = link.block;
            limit = base;
        }
        require(limit >= record->slot_size, "a native frame inside the stack's frames");
        frames.back().block = block;
        frames.add_native(count, slot_size);
        tier3_native_frame(context);
    }

    static void tier3_native_status(tier3::Context* context, tier3::NativeStatus status) {
        context->status = static_cast<std::uint32_t>(status);
        // No frame is left once the run's last one returned (tier3_finish).
        if (!tier3_self(context).frames_.empty()) tier3_native_frame(context);
    }

    static void tier3_native_exception(tier3::Context* context) {
        tier3_self(context).region_exception_ = std::current_exception();
        tier3_native_status(context, tier3::NativeStatus::Exception);
    }

    static tier3::NativeStatus tier3_native_of(tier3::Status status) {
        switch (status) {
        case tier3::Status::Ok: return tier3::NativeStatus::Ok;
        case tier3::Status::Fault: return tier3::NativeStatus::Fault;
        case tier3::Status::Trapped: return tier3::NativeStatus::Trapped;
        case tier3::Status::Left: return tier3::NativeStatus::Left;
        default: return tier3::NativeStatus::Exception;
        }
    }

    // The deoptimization values: one per SSA value of `program`.
    void tier3_values(tier3::Context& context, const tier3::Program& program) {
        if (tier3_values_.size() < program.ir.insts.size()) tier3_values_.resize(program.ir.insts.size());
        context.values = tier3_values_.data();
    }

    static std::uint64_t tier3_native_state(tier3::Context* context, std::uint32_t exit, const std::uint64_t* arguments,
                                            std::uint32_t count) {
        std::uint64_t result = 0;
        try {
            const auto* op = context->program->ir.exits[exit];
            const auto status = tier3_state(context, op, arguments, count, &result);
            // A scheduler operation can make a peer ready, but never runs
            // it or changes the current stack, whose innermost frame the
            // context describes already (tier3_native_sync).
            if (op->kind == nvr::ExitKind::Scheduler) {
                context->status = static_cast<std::uint32_t>(tier3_native_of(status));
            } else {
                tier3_native_status(context, tier3_native_of(status));
            }
        } catch (...) {
            tier3_native_exception(context);
        }
        return result;
    }

    static std::uint64_t tier3_native_check_reference(tier3::Context* context, std::uint32_t type, std::uint64_t bits) {
        try {
            tier3_native_status(context, tier3_native_of(tier3_check_reference(context, type, bits)));
        } catch (...) {
            tier3_native_exception(context);
        }
        return 0;
    }

    static std::uint64_t tier3_native_helper(tier3::Context* context, std::uint32_t exit, const std::uint64_t* arguments,
                                             std::uint32_t count) {
        std::uint64_t result = 0;
        try {
            context->region = context->program->ir.region;
            const auto status = tier3_helper(context, context->program->ir.exits[exit], arguments, count, &result);
            tier3_native_status(context, tier3_native_of(status));
        } catch (...) {
            tier3_native_exception(context);
        }
        return result;
    }

    // The callee's frame pushed (or the frame limit's trap), then its native
    // code, entered by the caller: the code a call enters is the IR
    // interpreter's (tier3_callee_code), as deep as the machine stack allows;
    // past that, or without code, the activation leaves at the callee's block 0.
    static std::uint64_t tier3_native_call(tier3::Context* context, std::uint32_t exit, std::uint32_t callee,
                                           const std::uint64_t* arguments, std::uint32_t count) {
        try {
            const auto& caller = *context->program;
            context->region = caller.ir.region;
            if (tier3_call(context, caller.ir.exits[exit], callee, arguments, count, caller.ir.programs[0]) ==
                tier3::Status::Trapped) {
                tier3_native_status(context, tier3::NativeStatus::Trapped);
                return 0;
            }
            return tier3_native_entry(context, callee);
        } catch (...) {
            tier3_native_exception(context);
            return 0;
        }
    }

    // After a push native code made itself (the call block's step is in C,
    // not yet added to the run's steps: nothing reads them before the next
    // flush, and no fault can come of the push).
    static std::uint64_t tier3_native_enter(tier3::Context* context, std::uint32_t callee) {
        try {
            context->region = context->program->ir.region;
            return tier3_native_entry(context, callee);
        } catch (...) {
            tier3_native_exception(context);
            return 0;
        }
    }

    // A call of `callee` ends the chain, because there is no code for it. A
    // function that is called at the bottom of a deep recursion and inlined
    // everywhere else would stay cold for long, and end one chain after
    // another. Such a call counts as more arrivals than one, by what it costs:
    //
    // - Each activation the chain loses returns on its own, through the
    //   runtime. Making a function's code takes about as long as `per_block`
    //   of those returns for each of its blocks, and a little for itself.
    // - The code is made once the calls have lost `share` times that, so that
    //   it adds at most about 1 / share to the time of a run that never calls
    //   the function again.
    // - Two thresholds stand before native code, one for the program and one
    //   for its machine code. The arrivals of both together are that loss.
    //
    // A chain that is short for the size of its callee adds nothing.
    void tier3_chain_lost(std::uint32_t callee) {
        constexpr std::uint64_t per_block = 2000, own_blocks = 8, share = 20;
        const std::uint64_t lost = frames_.size() - std::min(frames_.size(), tier3_chain_base_);
        const auto& options = tier_->options();
        const auto thresholds = std::uint64_t{options.region_after} + options.native_after;
        const auto arrivals = lost * thresholds / (per_block * share * (image_.functions[callee].blocks.size() + own_blocks));
        if (arrivals == 0) return;
        const auto* program = callee < function_programs_.size() ? function_programs_[callee] : nullptr;
        if (program == nullptr) tier_->credit_region(callee, arrivals);
        else if (tier_->native_code(*program, tier3_variant()) == nullptr) tier_->credit_native(program->program_id, arrivals);
    }

    // The callee's native code, entered by the caller, once its frame is
    // pushed, unless the machine stack is below the chain's floor
    // (tier3::Context::stack_floor) or there is no code: the activation then
    // leaves at the callee's block 0. This frame is below the caller's, so
    // its address is a bound on the caller's stack pointer.
    static std::uint64_t tier3_native_entry(tier3::Context* context, std::uint32_t callee) {
        const auto* code = tier3_callee_code(context, callee);
        if (code == nullptr) tier3_self(context).tier3_chain_lost(callee);
        if (code == nullptr || !code->machine || util::stack_bounds::here() < context->stack_floor) {
            tier3_leave(context, 0);
            tier3_native_status(context, tier3::NativeStatus::Left);
            return 0;
        }
        ++context->native_depth;
        context->program = code;
        context->region = code->ir.region;
        context->call_room = tier3::call_room(context->max_frames, context->frames->size);
        auto& self = tier3_self(context);
        self.tier3_values(*context, *code);
        self.tier3_cache_callee(callee, *code);
        ++self.native_counts_.helper_entries;
        tier3_native_status(context, tier3::NativeStatus::Ok);
        return reinterpret_cast<std::uint64_t>(code->machine->address() + code->entry_code.at(0));
    }

    // Fills the callee's cell (tier3::CalleeCell) after the enter helper
    // entered `code` as the native code of the run's program of `callee`, so
    // that native code enters it again without the helper while what the
    // helper settled from the program and the variant alone still holds:
    // the run's own fast-call variant (Profile and Checkable keep the helper),
    // no clean slots at entry 0 (whose NaNs the helper checks), and machine
    // code with its entry 0 made. What depends on the call (the argument
    // widths, the machine stack, the frame limit) is checked by the native code
    // that uses the cell. The dispatcher drops floating-point cells before a
    // nondefault chain, and use_program clears a cell when its program changes.
    void tier3_cache_callee(std::uint32_t callee, const tier3::Program& code) {
        if (!tier3::fast_calls(code.ir.variant) || code.ir.variant != tier3_variant() || callee >= tier3_cells_.size()) return;
        const auto* program = callee < function_programs_.size() ? function_programs_[callee] : nullptr;
        if (program == nullptr || !code.machine) return;
        if (!code.ir.clean_slots.empty() && !code.ir.clean_slots.front().empty()) return;
        if (code.entry_code.at(0) == jit::native::lazy) return;
        if (code.ir.max_inline_depth > tier3::spare_frames) return;
        auto& cell = tier3_cells_[callee];
        cell.program = &code;
        cell.region = code.ir.region;
        cell.entry = code.machine->address() + code.entry_code.at(0);
    }

    static std::uint64_t tier3_native_return(tier3::Context* context, std::uint64_t value, std::uint64_t blocks,
                                             std::uint32_t words) {
        try {
            context->region = context->program->ir.region;
            ++tier3_self(context).native_counts_.helper_returns;
            tier3_native_status(context, tier3_native_of(tier3_return(context, value, true, blocks, words)));
        } catch (...) {
            tier3_native_exception(context);
        }
        return value;
    }

    static std::uint64_t tier3_native_leave(tier3::Context* context, std::uint32_t block) {
        try {
            context->region = context->program->ir.region;
            tier3_leave(context, block);
            tier3_native_status(context, tier3::NativeStatus::Ok);
        } catch (...) {
            tier3_native_exception(context);
        }
        return 0;
    }

    static std::uint64_t tier3_native_deoptimize(tier3::Context* context, std::uint32_t state, std::uint32_t reason) {
        try {
            context->region = context->program->ir.region;
            tier3_deoptimize(context, &context->program->ir, state, static_cast<tier3::Reason>(reason), context->values);
            tier3_native_status(context, tier3::NativeStatus::Ok);
        } catch (...) {
            tier3_native_exception(context);
        }
        return 0;
    }

    static std::uint64_t tier3_native_evaluate(tier3::Context* context, std::uint32_t inst, std::uint64_t a,
                                               std::uint64_t b) {
        bool failed = false;
        const auto value = lift::evaluate(context->program->ir.insts[inst].lifted, a, b, failed);
        tier3_native_status(context, failed ? tier3::NativeStatus::Fault : tier3::NativeStatus::Ok);
        return value;
    }

    // A Budget of native code that does not fit the room: where a request's
    // next clock read is what stops it, the clock is read here, as the
    // dispatcher reads it after such a deoptimization (clock_read_early), and
    // the code goes on with every frame and activation as it is. Another
    // nearer limit, a deadline that has passed and a cancellation deoptimize.
    // A run with tasks reads ahead of the dispatcher (tier3_read_ahead).
    // Only the counters of the context are read: native frames may not be in
    // the frame stack yet.
    // The turns of a TextRun (Context::run_steps) get room of their own beside
    // the interval, unless another limit is nearer: then the clock is not read.
    // Their steps count towards the next reading, which is due as if they had
    // no such room, so the first Budget after them can ask for it.
    static std::uint64_t tier3_native_renew_room(tier3::Context* context) noexcept {
        auto& self = tier3_self(context);
        const auto run = std::exchange(context->run_steps, 0);
        if (context->allowance_limit == 0 || !self.limits_.request_cancelled || !self.frames_.budgets.empty()) return 0;
        context->region = context->program->ir.region;
        self.tier3_count(*context);
        const bool tasks = self.tier3_tasks_;
        const auto from = self.tier3_blocks(*context);
        const auto most = from + std::min(self.limits_.max_steps - std::min(self.steps_, self.limits_.max_steps),
                                          context->allowance_limit - std::min(from, context->allowance_limit));
        if (run > most - from) {
            self.tier3_room(*context);
            return 0;
        }
        if (!(tasks ? self.tier3_read_ahead() : self.clock_read_early())) {
            // An append run goes on in the loop's own code.
            self.tier3_room(*context);
            return 0;
        }
        const auto left = tasks ? std::uint64_t{tier3::clock_interval} : self.request_check_at_ - self.steps_;
        const auto next = left > std::numeric_limits<std::uint64_t>::max() - from
                              ? std::numeric_limits<std::uint64_t>::max()
                              : from + left;
        context->allowance = std::min(context->allowance_limit, next);
        self.tier3_room(*context);
        if (run != 0) context->room = std::min(most, from + run + tier3::clock_interval);
        ++self.native_counts_.clock_reads;
        return 1;
    }

    static constexpr tier3::NativeHelpers tier3_native_helpers_{
        &State::tier3_native_state,  &State::tier3_native_check_reference, &State::tier3_native_helper,
        &State::tier3_native_call,   &State::tier3_native_return,          &State::tier3_native_leave,
        &State::tier3_native_deoptimize, &State::tier3_native_evaluate,         &State::tier3_native_enter,
    };

    static constexpr tier3::Helpers tier3_helpers_{
        &State::tier3_frame,   &State::tier3_run_constant, &State::tier3_state,       &State::tier3_check_reference,
        &State::tier3_helper,  &State::tier3_write_back,   &State::tier3_deoptimize,  &State::tier3_leave,
        &State::tier3_call,    &State::tier3_callee_code,  &State::tier3_return,      &State::tier3_set_element,
        &State::tier3_check_heap, &State::tier3_record_dispatch, &State::tier3_inlined_helper,
    };

    // Whether every slot the entry's code takes as clean
    // (Function::clean_slots) holds no NaN but the canonical NaN of its float
    // format. An uninitialized slot holds no value: its bits, which a frame
    // that native code pushed leaves as they were, are read by nothing, so
    // they do not count.
    static bool tier3_clean_entry(const tier3::Function& fn, std::uint32_t entry, const std::uint64_t* slots,
                                  const std::uint8_t* initialized) {
        if (entry >= fn.clean_slots.size()) return true;
        for (const auto slot : fn.clean_slots[entry]) {
            if (initialized[slot] == 0) continue;
            if (tier3::canonical_nan(slots[slot], fn.slot_types[slot].width) != slots[slot]) return false;
        }
        return true;
    }

    // Whether any of the initialized flags [begin, end) is set, read eight
    // flags (a 64-bit word) at a time.
    static bool tier3_any_initialized(const std::uint8_t* initialized, std::size_t begin, std::size_t end) {
        std::size_t slot = begin;
        for (; slot + sizeof(std::uint64_t) <= end; slot += sizeof(std::uint64_t)) {
            std::uint64_t word;
            std::memcpy(&word, initialized + slot, sizeof(word));
            if (word != 0) return true;
        }
        for (; slot < end; ++slot) {
            if (initialized[slot] != 0) return true;
        }
        return false;
    }

#ifdef NEURA_TEST_FRAME_HOOKS
    // Overwrites every slot of a sparse run that the liveness calls dead, in
    // every frame, with a wrong word and either flag: when a request leaves
    // for its service (`waiting`) and when its answer has moved the frame on.
    // Whatever read such a slot, in the request, in a callback or after it,
    // would then give another result.
    void tier3_poison_request(bool waiting) {
        static const bool enabled = std::getenv("NEURA_TIER3_TEST_POISON_REQUESTS") != nullptr;
        if (!enabled || scheduler_ || !tier3_ || !tier3::sparse_frames(tier3_variant())) return;
        for (std::size_t i = 0; i < frames_.size(); ++i) {
            auto frame = frames_[i];
            const auto& live = tier3_liveness_.try_emplace(frame.function, image_, frame.function).first->second;
            const auto& function = image_.functions[frame.function];
            const bool top = i + 1 == frames_.size();
            const auto dead = [&](std::uint32_t slot) {
                if (top && !waiting) return live.dead_scalar(frame.block, slot);
                // A caller goes on where its callee returns.
                if (!top && !frames_.header(i + 1).boundary) return live.dead_scalar(frames_.header(i + 1).return_block, slot);
                // A frame at its request, on top or under a callback.
                bool found = false;
                for (const auto& exit : function.blocks[frame.block].exits) {
                    if (exit.kind != nvr::ExitKind::Host) continue;
                    found = true;
                    if (!live.dead_scalar(exit.resume, slot) || !live.dead_scalar(exit.error_resume, slot)) return false;
                }
                return found;
            };
            for (std::uint32_t slot = 0; slot < function.frame_types.size(); ++slot) {
                if (!dead(slot)) continue;
                const auto count = tier3::poisoned_slots().fetch_add(1, std::memory_order_relaxed);
                frame.slots[slot] = 0xDEADBEEFCAFEF00DULL;
                frame.initialized[slot] = static_cast<std::uint8_t>((count / 3) & 1U);
            }
        }
    }
#endif

    // Whether a step in native code may have left `slot` out of the innermost
    // frame, which is at `block` (prune_dead_frame_slots): the run has sparse
    // frames, and nothing reads the slot before it is written. In any other
    // run the slot holds its value, which the tier checks compare.
    bool tier3_dead_slot(std::uint32_t block, std::uint32_t slot) {
        if (!tier3::sparse_frames(tier3_variant())) return false;
        const auto function = frames_.back().function;
        return tier3_liveness_.try_emplace(function, image_, function).first->second.dead_scalar(block, slot);
    }

    // Writes 0 into such a slot. Native code that left it out can leave the
    // word the stack held before, which a later entry marks initialized: a NaN
    // that is not canonical would keep the frame out of code that takes the
    // slot as clean until the slot is written. A word too wide for the slot
    // may stay: an entry checks the width of the slots it reads, and it reads
    // no dead one.
    bool tier3_clear_dead(std::uint32_t block, std::uint32_t slot) {
        if (!tier3_dead_slot(block, slot)) return false;
        frames_.back().slots[slot] = 0;
        return true;
    }

    // The initialized flags of a frame the dispatcher enters a program with
    // are what the image proves (tier2.cpp, analyse_flags): 0 or 1 where the
    // fact says so, and equal where two slots share a fact. A frame that
    // differs aborts the process, for NEURA_TIER3_VERIFY. The flag of a dead
    // slot can differ in a sparse frame, and nothing reads it.
    template <typename Flags>
    void tier3_check_flag_facts(const tier2::Region& program, const tier2::Region::Entry& entry,
                                const Flags& initialized) {
        std::map<std::uint32_t, std::uint32_t> seen;
        for (std::uint32_t slot = 0; slot < entry.flags.size() && slot < program.slot_widths.size(); ++slot) {
            const auto fact = entry.flags[slot];
            if (fact == tier2::Region::flag_unknown || tier3_dead_slot(entry.block, slot)) continue;
            const std::uint32_t flag = initialized[slot] ? 1 : 0;
            bool wrong = false;
            if (fact <= 1) {
                wrong = flag != fact;
            } else {
                const auto [it, first] = seen.try_emplace(fact, flag);
                wrong = !first && it->second != flag;
            }
            if (wrong) {
                std::fprintf(stderr,
                             "neura: NEURA_TIER3_VERIFY: the frame at function %u block %u has the initialized flag of slot %u "
                             "as %u, against the fact %u of the image analysis\n",
                             program.function, entry.block, slot, flag, fact);
                std::abort();
            }
        }
    }

    // A frame the dispatcher enters a program with is one of the combinations
    // the analysis of unset reads found to arrive there (Entry::arrivals): the
    // flags of the slots in doubt, and the constants of the slots that decide
    // exits. A frame that is none of them aborts the process, for
    // NEURA_TIER3_VERIFY. A slot that counts as not written can be written (by
    // a scheduler operation), and a dead slot can differ in a sparse frame. A
    // slot of Entry::unset that is not set holds the word zero.
    void tier3_check_arrivals(const tier2::Region& program, const tier2::Region::Entry& entry, const std::uint64_t* slots,
                              const std::uint8_t* initialized) {
        if (program.tracked.empty()) return;
        const auto& written_later = tier3_scheduler_slots(program.function);
        const auto same = [&](const std::vector<std::uint64_t>& arrival) {
            for (std::size_t i = 0; i < program.tracked.size(); ++i) {
                const auto [slot, flag] = program.tracked[i];
                if (tier3_dead_slot(entry.block, slot)) continue;
                const auto expected = arrival[i];
                if (expected == tier2::Region::no_value) continue;
                if (flag) {
                    const bool set = initialized[slot] != 0;
                    if (set != (expected != 0) && !(set && written_later.contains(slot))) return false;
                } else if (initialized[slot] == 0 || slots[slot] != expected) {
                    return false;
                }
            }
            return true;
        };
        for (const auto slot : entry.unset) {
            if (initialized[slot] != 0 || slots[slot] == 0) continue;
            std::fprintf(stderr, "neura: NEURA_TIER3_VERIFY: function %u is entered at block %u with a word in the unset slot %u\n",
                         program.function, entry.block, slot);
            std::abort();
        }
        if (std::ranges::any_of(entry.arrivals, same)) return;
        std::fprintf(stderr,
                     "neura: NEURA_TIER3_VERIFY: the frame at function %u block %u is none of the %zu the entry analysis found\n",
                     program.function, entry.block, entry.arrivals.size());
        std::abort();
    }

    // The slots the scheduler operations of `function` write, and those a host
    // request does where both its continuations are one block.
    const std::set<std::uint32_t>& tier3_scheduler_slots(std::uint32_t function) {
        const auto [it, made] = tier3_scheduler_slots_.try_emplace(function);
        if (!made) return it->second;
        for (const auto& block : image_.functions[function].blocks) {
            for (const auto& exit : block.exits) {
                if (exit.kind != nvr::ExitKind::Scheduler && exit.kind != nvr::ExitKind::Host) continue;
                for (const auto& assignment : exit.assignments) it->second.insert(assignment.slot);
                it->second.insert({exit.result_slot, exit.error_slot});
            }
        }
        return it->second;
    }

    // Whether the innermost frame passes the checks run_program makes before
    // it enters `published` at entries[entry_index]; `selected` is then the
    // code to run. The code of an entry is made now if it is made on first
    // use; an entry without machine code (`address` null, where native code
    // runs) is refused.
    bool tier3_admit(const tier3::Program& published, std::uint32_t entry_index, bool float_default,
                     tier3::Program::EntryCode& selected) {
        const auto& initial = published.for_entry(entry_index);
        selected = {&initial, nullptr, entry_index};
        if (tier3_native_ && initial.machine) {
            tier3::EntryWork work;
            if (initial.entry_code.at(entry_index) == jit::native::lazy) {
                const TierTimes::Scope timing(times_, TierTimes::Category::Tier1);
                selected = initial.entry(image_, entry_index, work);
            } else {
                selected = initial.entry(image_, entry_index, work);
            }
            selected.owner = &initial;
            selected.entry = entry_index;
            if (work.bytes != 0 || !work.failure.empty()) tier_->note_native_entry(published, work, selected.osr);
            if (work.start) tier_->note_native_entry(published, *work.start, false);
            if (work.refused || (work.start && work.start->refused)) tier_->withdraw_native(initial);
        }
        const auto& code = *selected.program;
        const auto& entered = *code.ir.region;
        auto frame = frames_.back();
        const auto& entry = entered.entries[entry_index];
        // Native float code (the program's, or an inline sqrt's) runs only
        // in the default floating-point environment.
        bool refuse = (entered.uses_float || code.ir.uses_float) && !float_default;
        refuse = refuse || (tier3_native_ && code.machine && selected.address == nullptr);
        refuse = refuse || !tier2::entry_reads_hold(entered, entry, frame.slots, frame.initialized);
        // The machine code of a function program's entry 0 takes the
        // initialized flag of every slot but a parameter as 0, as a call
        // leaves the callee's frame (jit/tier3_lower.cpp, simplify_phis).
        if (tier3_native_ && code.machine && entered.program && entry.block == 0 && !refuse) {
            refuse = tier3_any_initialized(frame.initialized, entered.parameter_count, entered.slot_widths.size());
        }
        // NEURA_TIER3_VERIFY=1 or =code: the flags the image proves at this block
        // (Region::Entry::flags) are the frame's.
        const bool verify = code.verify && tier3_native_ && code.machine;
        if (verify) tier3_check_flag_facts(entered, entry, frame.initialized);
        refuse = refuse || frames_.size() + code.ir.max_inline_depth > limits_.max_frames;
        if (!refuse) tier2::clear_unset_slots(entry, frame.slots, frame.initialized);
        // The same setting: the frame is one that the analysis behind
        // Region::Entry::unset knows.
        if (verify && !refuse) tier3_check_arrivals(entered, entry, frame.slots, frame.initialized);
        if (refuse || tier3_clean_entry(code.ir, selected.index, frame.slots, frame.initialized)) return !refuse;
        for (const auto slot : code.ir.clean_slots[selected.index]) {
            const auto word = frame.slots[slot];
            if (!frame.initialized[slot] || tier3::canonical_nan(word, code.ir.slot_types[slot].width) == word) continue;
            if (!tier3_clear_dead(entry.block, slot)) return false;
        }
        return true;
    }

    // The native code of `function`'s program and the entry it has at
    // `block`, or null: for a program that will not be formed again, which is
    // most of what a warm image runs. It reads only what every run of the
    // image shares (TierCache::final_program, the program's entries, its
    // native code), so that a run's own block plans, one table per function
    // and execution, are read for the blocks that run outside native code.
    // The other programs, and entries without code, are looked up in the
    // plans, which count the arrivals that form them.
    const tier3::Program* tier3_final_code(std::uint32_t function, std::uint32_t block, std::uint32_t& entry_index) {
        const auto* program = tier_->final_program(function);
        if (program == nullptr) return nullptr;
        const auto* entry = program->entry_at(block);
        if (entry == nullptr) return nullptr;
        const auto* published = tier3_code(*program, false);
        if (published == nullptr) return nullptr;
        entry_index = static_cast<std::uint32_t>(entry - program->entries.data());
        // An entry whose code is not made yet is counted by the plans as any
        // block is: only one that runs often is worth its code, or one of a
        // nest whose other code is due.
        if (tier3_native_ && entry_index == 0 && published->starts_apart()) {
            if (!published->wants_entry(0, tier3_run_)) return nullptr;
        } else if (tier3_native_) {
            const auto& code = published->for_entry(entry_index);
            if (code.machine && code.entry_code.at(entry_index) == jit::native::lazy &&
                code.lazy_entries[entry_index].address.load(std::memory_order_relaxed) == nullptr &&
                code.lazy_entries[entry_index].outward.load(std::memory_order_relaxed) == nullptr &&
                !code.nest_due(entry_index)) {
                return nullptr;
            }
        }
        // As region_for does where it finds the program: the calls of the
        // run enter this version from here on.
        if (function >= function_programs_.size() || function_programs_[function] != program) use_program(function, *program);
        return published;
    }

    // Where tier3_go_on went on last in this chain of activations. The frames
    // of a recursion return into one block of one function, one by one: its
    // code, once found, stays the code of a program that is not formed again.
    struct WentOn {
        std::uint32_t function = 0;
        std::uint32_t block = 0;
        std::uint32_t index = 0;
        const tier2::Region* program = nullptr;
        const tier3::Program* published = nullptr;
    };

    // After an activation left native code: whether the run goes on in
    // machine code at the innermost frame's block without a round of the
    // dispatcher (run_regions), which would enter the same code. `selected`
    // is that code. It asks what the dispatcher's loop asks before it enters
    // a program: blocks left in the allowance (a request's next clock read),
    // no open call budget, native code made for this block, and the
    // entry's checks. The step limit is the entry's own checkpoint's, as it
    // is there.
    bool tier3_go_on(tier3::Context& context, tier3::Program::EntryCode& selected, WentOn& last) {
        if (tier3_blocks(context) >= context.allowance || !tier3_shared_lookup() || finished_ || pending_ ||
            tier0_workspace_.block) {
            return false;
        }
        // The counts of a chain beside a scheduler share a word: a new chain
        // starts before the steps reach the end of their field.
        if (tier3_tasks_ && tier3_blocks(context) >= tier3::packed::chain_steps) return false;
        // A channel operation left for a cancelled request.
        if (limits_.request_cancelled && limits_.interrupted()) return false;
        // A host request can have changed the floating-point environment;
        // the dispatcher publishes the new one (tier3_publish).
        if (lift::float_environment_is_default() != context.float_default) return false;
        const auto frame = frames_.back();
        if (last.published == nullptr || last.function != frame.function || last.block != frame.block ||
            function_programs_[frame.function] != last.program) {
            last.published = tier3_final_code(frame.function, frame.block, last.index);
            if (last.published == nullptr) return false;
            last.function = frame.function;
            last.block = frame.block;
            last.program = function_programs_[frame.function];
        }
        return tier3_admit(*last.published, last.index, context.float_default, selected) && selected.program->machine;
    }

    // Whether native code may be entered by tier3_final_code: function
    // programs run, whole chains of them (region_for's single-frame regions
    // serve call budgets and fleets), and no check looks at each activation.
    // A scheduler does not either where native code runs beside it
    // (tier3_tasks_allowed): what it decides, it decides at scheduler exits
    // and polls, which end native code.
    bool tier3_shared_lookup() const {
        return tier3_ && programs_ && !tier_check_ && frames_.budgets.empty() &&
               (!scheduler_ || (tier3_tasks_ && !scheduler_->deciding));
    }

    // The blocks run since the dispatcher entered native code.
    std::uint64_t tier3_blocks(const tier3::Context& context) const {
        return tier3_tasks_ ? tier3::packed::steps(context.C) : context.C;
    }

    // A native program entered at entries[entry_index] by the dispatcher: the
    // checks run_program makes, then the code runs until it ends. An
    // activation that ends by leaving, at a return into a caller without an
    // activation or at a callee it could not enter, goes on in the native
    // code there when it can (tier3_go_on): the machine stack is back where
    // it was, and C, K and the room go on counting. At every ending every
    // frame is as tier 1 would have it, the innermost frame's block is where
    // the run goes on, and the steps are in the run's. `limit`: the blocks
    // the run may make when a request's clock is read on the way
    // (tier3::Context::allowance_limit).
    RegionOutcome run_native_program(const tier3::Program& published, std::uint32_t entry_index, std::uint64_t allowance,
                                     std::uint64_t limit = 0) {
        const bool float_default = lift::float_environment_is_default();
        tier3::Program::EntryCode selected{};
        if (!tier3_admit(published, entry_index, float_default, selected)) {
            ++region_counts_.refused;
            ++native_counts_.refused;
            return {0, true};
        }
        const auto& code = *selected.program;
        const auto& entered = *code.ir.region;
        ++region_counts_.entries;
        ++native_counts_.entered;
        if (selected.osr) ++native_counts_.osr_entries;
        auto& context = tier3_begin();
        context.allowance = allowance;
        context.allowance_limit = limit;
        context.native_depth = 0;
        context.region = &entered;
        context.next_block = 0;
        tier3_publish(context, float_default);
        tier3_room(context);
        tier3::Result result;
        if (tier3_native_ && code.machine) {
            // The machine code, from the trampoline; an activation the
            // dispatcher entered ends its Return as a Leave.
            context.run_constants = const_values_.data();
            context.functions = tier3_native_helpers_;
            context.frames = frames_.record();
            context.max_frames = limits_.max_frames;
            context.inline_calls = 0;
            context.inline_returns = 0;
            context.sync_frames = &State::tier3_native_sync;
            context.count_frames = &State::tier3_native_count;
            // This function's frame stays on its stack, whatever thread a
            // request on that stack goes on on: one floor for all it enters.
            const std::uint64_t stack_floor = util::stack_bounds::chain_floor();
            WentOn last;
            const bool record_exits = tier_->options().record_statistics || tier_exits_enabled();
            for (;;) {
                const auto depth = frames_.size();
                const auto& running = *selected.program;
                context.native_depth = 1;
                tier3_chain_base_ = frames_.size();
                context.status = 0;
                context.program = &running;
                context.region = running.ir.region;
                tier3_values(context, running);
                tier3_native_frame(&context);
                const auto before = context.C;
                running.enter(context, selected.address, stack_floor);
                const auto steps = tier3_tasks_ ? tier3::packed::steps(context.C - before) : context.C - before;
                running.count_lazy(selected.index, steps);
                result.outcome = static_cast<tier3::Outcome>(context.outcome);
                if (selected.owner) {
                    const bool stays = result.outcome == tier3::Outcome::Deopt && context.reason == tier3::Reason::Budget;
                    selected.owner->count_nest(selected.entry, steps, stays);
                }
                if (result.outcome == tier3::Outcome::Return) result.outcome = tier3::Outcome::Leave;
                if (record_exits && (result.outcome == tier3::Outcome::Deopt || result.outcome == tier3::Outcome::Leave) &&
                    frames_.size() > depth) {
                    const auto ended = frames_.back();
                    auto& exit = native_exits_[{ended.function, ended.block}];
                    ++exit.times;
                    exit.callers += frames_.size() - depth;
                }
                if (result.outcome != tier3::Outcome::Leave || !tier3_go_on(context, selected, last)) break;
                ++native_counts_.continued;
            }
            region_counts_.calls += context.inline_calls;
            region_counts_.returns += context.inline_returns;
        } else {
            result = tier3::interpret(context, code, selected.index, false);
        }
        // Tier 0's next reading of the clock is due from where native code went
        // past the last one. A block at tier 1 that goes past one makes it where
        // tier 0 does.
        if (steps_ <= request_check_at_) request_read_ahead_ = false;
        tier3_count_fast(context);
        const auto blocks = tier3_blocks(context);
        bool deoptimized = false;
        switch (result.outcome) {
        case tier3::Outcome::Leave:
            ++region_counts_.leaves;
            ++native_counts_.left;
            break;
        case tier3::Outcome::Deopt:
            deoptimized = true;
            switch (context.reason) {
            case tier3::Reason::Budget: ++region_counts_.budget; ++native_counts_.budget; break;
            case tier3::Reason::Checks: ++region_counts_.checks; ++native_counts_.checks; break;
            case tier3::Reason::Selectors: ++region_counts_.selectors; ++native_counts_.selectors; break;
            case tier3::Reason::References: ++region_counts_.references; ++native_counts_.references; break;
            case tier3::Reason::StateTraps: ++region_counts_.state_traps; ++native_counts_.state_traps; break;
            case tier3::Reason::Guards: ++region_counts_.checks; ++native_counts_.guards; break;
            case tier3::Reason::Exits: ++region_counts_.exits; ++native_counts_.exits; break;
            case tier3::Reason::FrameReplay:
            case tier3::Reason::Kept: break;
            }
            break;
        case tier3::Outcome::Trapped:
            // A helper's fault became the run's trap: the block that
            // trapped is the finished event's round, not this activation's.
            return {blocks - 1, true};
        case tier3::Outcome::Exception: std::rethrow_exception(std::exchange(region_exception_, nullptr));
        case tier3::Outcome::Return: throw std::logic_error("tier 3: the first activation returned a value");
        }
        // The task parked in a helper, and its frames are its own again.
        if (parked()) return {blocks, false};
        const auto frame = frames_.back();
        // What each block did feeds only the cache's statistics
        // (TierCache::add_region_events and add_native_events), which drops it
        // when it records none: no plan is read and no map node is made then.
        if (tier_->options().record_statistics) {
            auto& ended = block_plan(frame.function, frame.block);
            ++(deoptimized ? ended.region_deopts : ended.region_leaves);
            if (deoptimized) ++native_deopts_[{frame.function, frame.block}];
        }
        return {blocks, deoptimized};
    }

    void flush_native_events() {
        if (!tier3_) return;
        tier_->add_native_events(native_counts_, native_deopts_, native_exits_);
        native_counts_ = {};
        native_deopts_.clear();
        native_exits_.clear();
    }

    std::vector<Execution::Tier3Frame> tier3_frames() const {
        std::vector<Execution::Tier3Frame> list;
        for (std::size_t i = 0; i < frames_.size(); ++i) {
            const auto& header = frames_.header(i);
            const auto count = image_.functions[header.function].frame_types.size();
            list.push_back({header.function, header.block, header.return_slot, header.return_block, header.boundary,
                            header.called_from, std::vector<std::uint64_t>(frames_.slots(i), frames_.slots(i) + count),
                            std::vector<std::uint8_t>(frames_.initialized(i), frames_.initialized(i) + count)});
        }
        return list;
    }

    std::vector<std::uint64_t> heap_snapshot() const {
        auto words = heap_.snapshot();
        words.push_back(live_cells_);
        words.push_back(settled_peak_cells());
        words.push_back(next_collection_);
        return words;
    }

    Execution::Tier3Ending tier3_run(const tier3::Program& program, std::uint32_t entry) {
        // This test entry bypasses cache selection. A mismatched program
        // would omit a barrier or use a nonexistent sequence flag.
        if (tier3::concurrent_variant(program.ir.variant) != static_cast<bool>(concurrent_gc_))
            throw std::invalid_argument("Tier 3 program and execution have different GC policies");
        if (!started_) start();
        if (tier3::task_variant(program.ir.variant) != tier3_tasks_)
            throw std::invalid_argument("Tier 3 program and execution count polls differently");
        auto& context = tier3_begin();
        context.allowance = std::numeric_limits<std::uint64_t>::max();
        context.native_depth = 0;
        context.region = program.ir.region;
        context.next_block = 0;
        tier3_publish(context, lift::float_environment_is_default());
        tier3_room(context);
        // Tests only: the step limit of a stopped run does not apply.
        if (!tier3_tasks_) context.room = std::numeric_limits<std::uint64_t>::max();
        const auto result = tier3::interpret(context, program, entry, false);
        return {static_cast<unsigned>(result.outcome), static_cast<unsigned>(context.reason), context.next_block,
                context.C};
    }
