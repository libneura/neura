// Tier 2 regions (docs/runtime/NVM.md, "Execution tiers"). Included inside
// Execution::State in machine.cpp; the region programs are in tier2.hpp.
//
// The dispatcher enters a region at a block that has one, runs its blocks
// one after another, and returns when the region leaves to a block outside
// it or deoptimizes. Nothing a region does is visible as a difference from
// running its blocks one at a time at tier 1:
//
// - Steps. Each block a region completes is one step, added in bulk when
//   the region ends (to the run, to the function under --profile, and to
//   the running task). Nothing in a region reads the count, and Budget
//   checks guarantee that the step limit, the scheduler's quantum, and the
//   caller's allowance cannot be reached inside the region, so the trap or
//   the park happens at the same block, at tier 1.
// - Slots. Slot registers are written back, with their initialized flags,
//   whenever the region ends. A region allocates nothing, so no collection
//   can run while a reference lives only in a register.
// - Failures. A block commits only after every operation that can fail;
//   when one fails, the region writes back the state at the block's entry
//   and tier 1 runs the block, producing the trap (kind, reason, text,
//   function, block, callers) or the decline exactly as without regions.
// - Uninitialized slots. A slot read before any write on some path must be
//   initialized at entry, or the region is not entered; every other read
//   follows a write, and a slot never becomes uninitialized in a frame.
// - State operations inside a region use state()'s arguments, checks, and
//   traps. They read and write existing storage only. Portable function
//   programs can perform common checked accesses directly (program_state).
// - Native code. A region the cache has compiled (src/jit) runs as machine
//   code instead of interpret_region: the same program, op for op, with the
//   same entry checks, write-back, and counts around it, which are this
//   file's code for both.

    // A write of a state operation to heap or global storage, logged under
    // NEURA_TIER_CHECK=1 (checked_region).
    struct HeapWrite {
        bool global = false;
        bool field = false;
        std::uint64_t handle = 0;
        std::uint32_t index = 0;
        std::uint64_t old_value = 0;
        std::uint8_t old_initialized = 0;
        std::uint64_t new_value = 0;
        bool operator==(const HeapWrite&) const = default;
    };

    struct RegionOutcome {
        std::uint64_t blocks = 0;
        bool deoptimized = false;
    };

    // The region entered at the current block, or null. Counts arrivals at
    // a lifted, wired, or empty block until the image's threshold, then
    // asks the cache to form the region.
    const tier2::Region* region_for(std::uint32_t function, std::uint32_t block, BlockPlan& plan, bool single_frame) {
        // STEP budgets and fleet admission both require single-frame
        // regions. Drop the local entry choice on transitions, retaining
        // both caches in TierCache.
        if (plan.single_frame != single_frame) {
            plan.single_frame = single_frame;
            plan.region_state = BlockPlan::RegionState::Unknown;
            plan.region = nullptr;
            plan.region_threshold = 0;
            plan.program_entry = 0;
        }
        switch (plan.region_state) {
        case BlockPlan::RegionState::Settled:
            if (plan.region_threshold != 0 && tier_->count_region(function, block) >= plan.region_threshold) {
                // The cache may have formed the region again with more
                // blocks.
                const TierTimes::Scope timing(times_, TierTimes::Category::Tier1);
                if (plan.region && plan.region->program) {
                    // A program formed while blocks were pending: the cache
                    // forms it again, and the block enters the new version.
                    const auto program = tier_->program(function, plan.region_threshold);
                    const auto* entry = program.region ? program.region->entry_at(block) : nullptr;
                    if (program.region) use_program(function, *program.region);
                    plan.region = entry ? program.region : nullptr;
                    plan.program_entry =
                        entry ? static_cast<std::uint32_t>(entry - program.region->entries.data()) : 0;
                    // A later proof can close a loop, making this block an
                    // entry even though the current program cannot enter it.
                    plan.region_threshold = program.retry_after;
                    if (!entry && program.retry_after) plan.region_state = BlockPlan::RegionState::Counting;
                    return plan.region;
                }
                const auto resolved = tier_->region(function, block, plan.region_threshold);
                plan.region = resolved.region;
                plan.region_threshold = resolved.retry_after;
                reserve_region(plan.region);
            }
            return plan.region;
        case BlockPlan::RegionState::Unknown:
            if (plan.tier == BlockPlan::Tier::Counting) return nullptr;
            if (plan.tier == BlockPlan::Tier::Reference) {
                plan.region_state = BlockPlan::RegionState::Settled;
                return nullptr;
            }
            plan.region_state = BlockPlan::RegionState::Counting;
            plan.region_threshold = tier_->region_threshold(function, block);
            [[fallthrough]];
        case BlockPlan::RegionState::Counting: {
            const auto arrivals = tier_->count_region(function, block);
            if (arrivals < plan.region_threshold) return nullptr;
            // Forming a region is timed as tier 1 (--tier-stats).
            const TierTimes::Scope timing(times_, TierTimes::Category::Tier1);
            if (programs_ && !single_frame) {
                // The function's program, when it has one, replaces its
                // regions: the block enters it when it is one of its entries.
                const auto program = tier_->program(function, arrivals);
                if (!program.settled) {
                    plan.region_threshold = program.retry_after;
                    return nullptr;
                }
                if (program.region) {
                    use_program(function, *program.region);
                    const auto* entry = program.region->entry_at(block);
                    plan.region_state = BlockPlan::RegionState::Settled;
                    // A later proof can close a loop, making this block an
                    // entry even though the current program cannot enter it.
                    plan.region_threshold = program.retry_after;
                    if (!entry && program.retry_after) plan.region_state = BlockPlan::RegionState::Counting;
                    plan.region = entry ? program.region : nullptr;
                    plan.program_entry =
                        entry ? static_cast<std::uint32_t>(entry - program.region->entries.data()) : 0;
                    return plan.region;
                }
            }
            const auto resolved = tier_->region(function, block, arrivals);
            if (!resolved.settled) {
                plan.region_threshold = resolved.retry_after;
                return nullptr;
            }
            plan.region_state = BlockPlan::RegionState::Settled;
            plan.region = resolved.region;
            plan.region_threshold = resolved.retry_after;
            reserve_region(plan.region);
            return plan.region;
        }
        }
        return nullptr;
    }

    // The run's record of a function's program: the program a call enters.
    void use_program(std::uint32_t function, const tier2::Region& program) {
        if (function_programs_.size() != image_.functions.size()) function_programs_.resize(image_.functions.size());
#ifndef NEURA_WASM_RUNTIME
        // A native call of the function enters the program the cell holds
        // only while it is the run's program.
        if (function_programs_[function] != &program && function < tier3_cells_.size()) tier3_cells_[function] = {};
        // Revisit a partially settled caller only on its first binding in
        // another run. Large callers can cost more to rebuild than the
        // inlining saves. Leave those to the ordinary settlement path.
        if (tier3_ && !function_programs_[function]) {
            const auto variant = tier3_variant();
            const auto* published = tier_->native_code(program, variant);
            if (published && !published->pending_callees.empty() && published->ir.blocks.size() <= 128) {
                const TierTimes::Scope timing(times_, TierTimes::Category::Tier1);
                tier_->compile_native(program, variant);
            }
        }
#endif
        function_programs_[function] = &program;
    }

    // The register image of `program` (its constants and immediates, loaded
    // once, and its temporaries), made when the interpreter first enters it
    // in this run: native code has no use for it.
    void program_image(const tier2::Region& program) {
        if (program_images_.size() <= program.program_id) program_images_.resize(program.program_id + 1);
        auto& image = program_images_[program.program_id];
        if (!image.empty() || program.register_count == program.slot_widths.size()) return;
        image.assign(program.register_count - program.slot_widths.size(), 0);
        const auto base = program.slot_widths.size();
        for (const auto& constant : program.constants) {
            image[constant.reg - base] = const_values_[constant.index] & lift::mask_of(constant.width);
        }
        for (const auto& [r, value] : program.immediates) image[r - base] = value;
    }

    void reserve_region(const tier2::Region* region) {
        if (region && region_registers_.size() < region->register_count) {
            region_registers_.resize(region->register_count);
            region_initialized_.resize(region->register_count);
        }
    }

#ifndef NEURA_WASM_RUNTIME
    // Native code stops before a stretch of blocks that does not fit what is
    // left until a request's next clock read. Reads the clock there, so that
    // the next read is due 1024 steps from here and native code goes on
    // instead of tier 1 running the last blocks one at a time. Only a request
    // with time left goes on: past its deadline, or cancelled, it stops at
    // the step it would have stopped at without this. False also when the
    // clock was read at this step already, so another limit is the nearer.
    bool clock_read_early() {
        if (!limits_.request_cancelled || limits_.interrupted()) return false;
        const auto next = steps_ + std::min<std::uint64_t>(tier3::clock_interval, UINT64_MAX - steps_);
        if (next <= request_check_at_) return false;
        if (request_now() >= limits_.request_deadline) return false;
        request_check_at_ = next;
        return true;
    }
#endif

#ifndef NEURA_WASM_RUNTIME
    // The same for native code of a run with tasks, which stays in it. A
    // request that passes its deadline between two turns stops at the step
    // where tier 0 reads the clock, so those steps (request_check_at_) stay as
    // they are and this reading comes on top. It gives the code a whole
    // interval. When the code ends past request_check_at_, the step after it
    // makes that reading first (check_request).
    bool tier3_read_ahead() {
        if (limits_.interrupted() || request_ahead_at_ == steps_) return false;
        // A dump of the tasks is made at a poll outside native code.
        if (limits_.task_dump && limits_.task_dump->waiting()) return false;
        if (request_now() >= limits_.request_deadline) return false;
        request_read_ahead_ = true;
        request_ahead_at_ = steps_;
        return true;
    }
#endif

    // Runs regions from the current block while there are any, at most
    // `allowance` blocks in all. Returns the blocks run. When it returns,
    // the current block has no region, or a region deoptimized there, or
    // the allowance is spent: the next block runs at tier 1.
    std::uint64_t run_regions(std::uint64_t allowance, bool fleet_admission = false) {
        // The task that runs next is chosen before anything is checked, as
        // step() does it: a request that ends here ends after that decision.
        if (scheduler_ && scheduler_->deciding) return 0;
#ifndef NEURA_WASM_RUNTIME
        const auto limit = std::min(allowance, frames_.remaining_steps());
#endif
        if (limits_.request_cancelled) {
            check_request();
            allowance = std::min(allowance, request_check_at_ - steps_);
        }
        allowance = std::min(allowance, frames_.remaining_steps());
        std::uint64_t total = 0;
#ifdef NEURA_WASM_RUNTIME
        const auto initial_steps = steps_;
        const auto charged = [&] { return steps_ - initial_steps; };
#else
        const auto charged = [&] { return total; };
        const bool shared_lookup = !fleet_admission && tier3_shared_lookup();
#endif
        while (charged() < allowance) {
            if (finished_ || pending_ || tier0_workspace_.block || !started_ || frames_.empty()) break;
            if (scheduler_ && scheduler_->deciding) break;
            auto frame = frames_.back();
#ifndef NEURA_WASM_RUNTIME
            if (shared_lookup && frames_.budgets.empty()) {
                std::uint32_t entry = 0;
                if (const auto* code = tier3_final_code(frame.function, frame.block, entry)) {
                    time_as(TierTimes::Category::Regions);
                    const auto outcome = run_native_program(*code, entry, allowance - total, limit - total);
                    total += outcome.blocks;
                    // The clock can have been read on the way, at a Budget
                    // or a host request: what is left until the next read.
                    if (limits_.request_cancelled && !finished_) {
                        allowance = std::min(limit, total + (request_check_at_ - std::min(steps_, request_check_at_)));
                    }
                    if (outcome.deoptimized) {
                        // Beside a scheduler a Budget mostly ends at the
                        // quantum, and the clock is read at tier 0's steps.
                        if (tier3_tasks_ || tier3_context_.reason != tier3::Reason::Budget || !clock_read_early()) break;
                        allowance = std::min(limit, total + (request_check_at_ - steps_));
                    }
                    continue;
                }
            }
#endif
            auto& plan = block_plan(frame.function, frame.block);
            const auto* region = region_for(frame.function, frame.block, plan, fleet_admission || !frames_.budgets.empty());
            if (!region) break;
#ifdef NEURA_WASM_RUNTIME
            time_as(TierTimes::Category::Regions);
            const auto outcome = region->program ? run_program(*region, plan.program_entry, allowance - charged())
                                                : run_region(*region, allowance - charged());
#else
            // Function programs run as native programs (tier 3) when they
            // have one, else on the interpreter.
            const auto* native = jit_ && !region->program ? native_code(plan) : nullptr;
            const auto* code = region->program ? tier3_code(*region, false) : nullptr;
            time_as(TierTimes::Category::Regions);
            const auto outcome = tier_check_ ? checked_region(*region, allowance - total, native, plan.program_entry, code)
                                 : code      ? run_native_program(*code, plan.program_entry, allowance - total, limit - total)
                                 : region->program ? run_program(*region, plan.program_entry, allowance - total)
                                                   : run_region(*region, allowance - total, native);
#endif
            total += outcome.blocks;
#ifndef NEURA_WASM_RUNTIME
            // As above: native code can have read the clock on the way.
            if (code && limits_.request_cancelled && !finished_) {
                allowance = std::min(limit, total + (request_check_at_ - std::min(steps_, request_check_at_)));
            }
#endif
            if (outcome.deoptimized) break;
        }
        return total;
    }

#ifndef NEURA_WASM_RUNTIME
    // The native code of the plan's region, compiled by the cache the first
    // time any run asks (src/jit), or null: the region interpreter runs it.
    const jit::Program* native_code(BlockPlan& plan) {
        if (plan.native_region != plan.region) {
            // Compiling is timed as tier 1 (--tier-stats).
            const TierTimes::Scope timing(times_, TierTimes::Category::Tier1);
            plan.native = plan.region ? tier_->native(*plan.region) : nullptr;
            plan.native_region = plan.region;
        }
        return plan.native;
    }

    // The helpers of native code (jit::Context). Each runs the region
    // interpreter's code for its op and reports a failure the interpreter
    // deoptimizes for as status 1. An exception other than a Fault cannot
    // unwind through generated code: the helper keeps it and reports status
    // 2, and run_native rethrows it where the interpreter's exception would
    // have left the region, before any write-back.
    static std::uint64_t jit_check_reference(jit::Context* context, std::uint32_t type_index, std::uint64_t bits,
                                             std::uint64_t) {
        auto& self = *static_cast<State*>(context->owner);
        try {
            if (!(self.type(type_index).kind == nvr::TypeKind::Object && bits == 0 &&
                  self.image_.minor_version >= 2)) {
                self.typed_entry(bits, type_index);
            }
            context->status = 0;
        } catch (const Fault&) {
            context->status = 1;
        } catch (...) {
            self.region_exception_ = std::current_exception();
            context->status = 2;
        }
        return 0;
    }

    static std::uint64_t jit_state(jit::Context* context, std::uint32_t pc, std::uint64_t, std::uint64_t) {
        auto& self = *static_cast<State*>(context->owner);
        const auto& region = *context->region;
        const auto& op = region.code[pc];
        try {
            auto& arguments = self.region_arguments_;
            arguments.clear();
            for (unsigned i = 0; i < op.width; ++i) {
                arguments.push_back(context->registers[region.operands[op.other + i]]);
            }
            const auto result = self.state(*region.exits[op.index], arguments);
            context->status = 0;
            return result;
        } catch (const Fault&) {
            context->status = 1;
        } catch (...) {
            self.region_exception_ = std::current_exception();
            context->status = 2;
        }
        return 0;
    }

    static std::uint64_t jit_poll(jit::Context* context, std::uint32_t resume, std::uint64_t, std::uint64_t) {
        auto& self = *static_cast<State*>(context->owner);
        try {
            // As poll(), with the quantum out of reach (Budget).
            self.serve_dump_request_at(resume);
            ++self.scheduler_->polls;
            context->status = 0;
        } catch (...) {
            self.region_exception_ = std::current_exception();
            context->status = 2;
        }
        return 0;
    }

    // The region's native code: the region program compiled, with the same
    // ending as interpret_region's.
    void run_native(const jit::Program& native, const tier2::Region& region, std::uint64_t allowance,
                    std::uint64_t& done, std::uint32_t& next_block, bool& deoptimized) {
        ++region_counts_.native;
        auto& context = jit_context_;
        context.registers = region_registers_.data();
        context.initialized = region_initialized_.data();
        context.steps = &steps_;
        context.max_steps = limits_.max_steps;
        context.allowance = allowance;
        context.polls = scheduler_ ? &scheduler_->polls : nullptr;
        context.quantum = limits_.task_quantum;
        context.done = 0;
        context.next_block = 0;
        context.outcome = 0;
        context.status = 0;
        context.region = &region;
        native.run(context);
        done = context.done;
        next_block = context.next_block;
        deoptimized = true;
        switch (static_cast<jit::Outcome>(context.outcome)) {
        case jit::Outcome::Leave:
            deoptimized = false;
            ++region_counts_.leaves;
            break;
        case jit::Outcome::Budget: ++region_counts_.budget; break;
        case jit::Outcome::Checks: ++region_counts_.checks; break;
        case jit::Outcome::Selectors: ++region_counts_.selectors; break;
        case jit::Outcome::References: ++region_counts_.references; break;
        case jit::Outcome::StateTraps: ++region_counts_.state_traps; break;
        case jit::Outcome::Exits: ++region_counts_.exits; break;
        case jit::Outcome::Exception: std::rethrow_exception(std::exchange(region_exception_, nullptr));
        }
    }

#endif

    // The region interpreter: the region program, op by op.
    void interpret_region(const tier2::Region& region, std::uint64_t allowance, std::uint64_t& done,
                          std::uint32_t& next_block, bool& deoptimized) {
        auto* regs = region_registers_.data();
        auto* init = region_initialized_.data();
        const auto* code = region.code.data();
        std::uint32_t pc = 0;
        const auto deopt = [&](std::uint32_t block, std::uint64_t& counter) {
            next_block = block;
            deoptimized = true;
            ++counter;
        };
        for (bool running = true; running;) {
            const auto& op = code[pc++];
            switch (op.code) {
            case tier2::Code::Budget: {
                const auto& checkpoint = region.checkpoints[op.a];
                const auto used = steps_ + done;
                const bool steps_fit = used <= limits_.max_steps && limits_.max_steps - used >= checkpoint.steps;
                const bool allowed = allowance - done >= checkpoint.steps;
                const bool polls_fit = !scheduler_ || checkpoint.polls == 0 ||
                                       scheduler_->polls + checkpoint.polls < limits_.task_quantum;
                if (!steps_fit || !allowed || !polls_fit) {
                    deopt(op.block, region_counts_.budget);
                    running = false;
                }
                break;
            }
            case tier2::Code::Lift: {
                bool failed = false;
                const auto value = lift::evaluate(region.instructions[op.index], regs[op.a], regs[op.b], failed);
                if (failed) {
                    deopt(op.block, region_counts_.checks);
                    running = false;
                    break;
                }
                regs[op.dst] = value;
                if (op.flags & tier2::defines) init[op.dst] = 1;
                break;
            }
            case tier2::Code::Mask:
                regs[op.dst] = regs[op.a] & lift::mask_of(op.width);
                break;
            case tier2::Code::Move:
                regs[op.dst] = regs[op.a];
                break;
            case tier2::Code::Gather: {
                std::uint64_t value = 0;
                const auto* bits = region.gathers.data() + op.index;
                for (unsigned i = 0; i < op.width; ++i) value |= ((regs[bits[i].reg] >> bits[i].bit) & 1U) << i;
                regs[op.dst] = value;
                break;
            }
            case tier2::Code::Store:
                regs[op.dst] = regs[op.a];
                init[op.dst] = 1;
                break;
            case tier2::Code::Branch:
                pc = (regs[op.a] & 1U) != 0 ? op.target : op.other;
                break;
            case tier2::Code::Switch: {
                const auto index = regs[op.a];
                if (index >= op.width) {
                    deopt(op.block, region_counts_.selectors);
                    running = false;
                    break;
                }
                pc = region.operands[op.index + index];
                break;
            }
            case tier2::Code::Jump:
                done += op.flags & tier2::completes;
                pc = op.target;
                break;
            case tier2::Code::CheckRef: {
                const auto bits = regs[op.a];
                if (type(op.index).kind == nvr::TypeKind::Object && bits == 0 && image_.minor_version >= 2) break;
                try {
                    typed_entry(bits, op.index);
                } catch (const Fault&) {
                    deopt(op.block, region_counts_.references);
                    running = false;
                }
                break;
            }
            case tier2::Code::State: {
                auto& arguments = region_arguments_;
                arguments.clear();
                for (unsigned i = 0; i < op.width; ++i) arguments.push_back(regs[region.operands[op.other + i]]);
                try {
                    const auto result = state(*region.exits[op.index], arguments);
                    if (op.dst != nvr::absent) regs[op.dst] = result;
                } catch (const Fault&) {
                    deopt(op.block, region_counts_.state_traps);
                    running = false;
                }
                break;
            }
            case tier2::Code::Poll:
                if (scheduler_) {
                    // As poll(), with the quantum out of reach (Budget).
                    serve_dump_request_at(op.index);
                    ++scheduler_->polls;
                }
                break;
            case tier2::Code::Complete:
                ++done;
                break;
            case tier2::Code::Leave:
                done += op.flags & tier2::completes;
                next_block = op.target;
                ++region_counts_.leaves;
                running = false;
                break;
            case tier2::Code::Deopt:
#ifdef NEURA_WASM_RUNTIME
            case tier2::Code::CheckSlot:
#endif
            case tier2::Code::Call:
            case tier2::Code::Return:
            case tier2::Code::Dispatch:
            case tier2::Code::Helper:
            case tier2::Code::HostReady:
            case tier2::Code::Host:
                // Calls, returns, dispatches, helpers and host requests are
                // ops of function programs only (run_program).
                deopt(op.block, region_counts_.exits);
                running = false;
                break;
            }
        }
    }

    RegionOutcome run_region(const tier2::Region& region, std::uint64_t allowance
#ifndef NEURA_WASM_RUNTIME
                             , const jit::Program* native
#endif
    ) {
        auto frame = frames_.back();
        auto* regs = region_registers_.data();
        auto* init = region_initialized_.data();
        const auto slot_count = region.slots.size();
        for (std::size_t r = 0; r < slot_count; ++r) {
            regs[r] = frame.slots[region.slots[r]];
            init[r] = frame.initialized[region.slots[r]];
        }
        for (const auto r : region.entry_reads) {
            if (!init[r]) {
                ++region_counts_.refused;
                return {0, true};
            }
        }
        for (const auto& [r, width] : region.entry_canonical) {
            if ((regs[r] >> width) != 0) {
                ++region_counts_.refused;
                return {0, true};
            }
        }
        if (region.uses_float && !lift::float_environment_is_default()) {
            ++region_counts_.refused;
            return {0, true};
        }
        for (const auto& constant : region.constants) {
            regs[constant.reg] = const_values_[constant.index] & lift::mask_of(constant.width);
        }
        for (const auto& [r, value] : region.immediates) regs[r] = value;
        ++region_counts_.entries;
        std::uint64_t done = 0;
        std::uint32_t next_block = 0;
        bool deoptimized = false;
#ifndef NEURA_WASM_RUNTIME
        if (native) {
            run_native(*native, region, allowance, done, next_block, deoptimized);
        } else
#endif
            interpret_region(region, allowance, done, next_block, deoptimized);
        for (const auto r : region.written) {
            frame.slots[region.slots[r]] = regs[r];
            frame.initialized[region.slots[r]] = init[r];
        }
        frame.block = next_block;
        charge_call_steps(done);
        steps_ += done;
        if (limits_.profile) {
            if (scheduler_) current_task().steps += done;
            if (function_steps_.size() != image_.functions.size()) function_steps_.resize(image_.functions.size());
            function_steps_[region.function] += done;
        }
        tier_steps_.region += done;
        // For --tier-stats, kept in the block plans: no map work per run.
        block_plan(region.function, region.entry).region_steps += done;
        auto& ended = block_plan(region.function, next_block);
        ++(deoptimized ? ended.region_deopts : ended.region_leaves);
        return {done, deoptimized};
    }

#ifdef NEURA_WASM_RUNTIME
    // Common non-allocating operations can consume registers directly. Misses
    // have made no writes: state() still handles defaults, instrumentation,
    // multi-word stores and every exceptional case.
    bool program_state(const nvr::Exit& exit, std::uint64_t handle, std::uint64_t arg, std::uint64_t& result) {
        const auto item = heap_.find(handle);
        const auto receiver = exit.arguments.front().type;
        if (!item || !compatible(item, receiver)) return false;
        switch (exit.operation) {
        case nvr::StateOp::ReadField:
            if (reference_field_ || limits_.reference_pair_reservation || !heap_.initialized(item, exit.immediate))
                return false;
            result = heap_.field(item, exit.immediate);
            return true;
        case nvr::StateOp::WriteField:
            if (reference_field_ || limits_.reference_pair_reservation || heap_log_ || gc_journal_active()) return false;
            heap_.set_field(item, exit.immediate, arg);
            result = 0;
            return true;
        case nvr::StateOp::ReadElement:
            if (arg >= length(item)) return false;
            result = heap_.element(item, static_cast<std::size_t>(arg));
            return true;
        case nvr::StateOp::ReadLength:
            result = length(item);
            if (const auto* fields = components_of(receiver)) result /= fields->size();
            return true;
        case nvr::StateOp::ReadTag:
            result = heap_.type(item);
            return true;
        case nvr::StateOp::ReadVersion:
            result = heap_.version(item);
            return true;
        default:
            return false;
        }
    }
#endif

    // A function program (tier2.hpp, Region::program) on the interpreter,
    // entered at entries[entry_index]. Slot registers are the running
    // frame's slots; every other register is in the program's register
    // image. Calls and returns switch the program and the frame inside this
    // one loop, so nothing is left to unwind when it ends: at every point
    // where it can end, every frame is as tier 1 would have it, the
    // innermost frame's block is where the run goes on, and the completed
    // blocks have been added to the step counts. `done` holds the completed
    // blocks not yet added (all of one function); `blocks` counts every block
    // completed since the entry, for the allowance and the caller.
    RegionOutcome run_program(const tier2::Region& entered, std::uint32_t entry_index, std::uint64_t allowance) {
        {
            auto frame = frames_.back();
            const auto& entry = entered.entries[entry_index];
            bool refuse = entered.uses_float && !lift::float_environment_is_default();
            for (const auto slot : entry.reads) refuse = refuse || !frame.initialized[slot];
            for (const auto& [slot, width] : entered.narrow_slots) {
                if (refuse) break;
                refuse = frame.initialized[slot] && (frame.slots[slot] >> width) != 0;
            }
            if (refuse) {
                ++region_counts_.refused;
                return {0, true};
            }
        }
        ++region_counts_.entries;
        const bool float_default = lift::float_environment_is_default();
        const tier2::Region* program = &entered;
        std::uint32_t pc = entered.entries[entry_index].label;
        std::uint64_t done = 0;
        std::uint64_t blocks = 0;
#ifdef NEURA_WASM_RUNTIME
        const auto initial_steps = steps_;
#endif
        std::uint64_t* slots = nullptr;
        std::uint8_t* init = nullptr;
        std::uint64_t* temps = nullptr;
        std::size_t slot_count = 0;
        const auto load_frame = [&] {
            auto frame = frames_.back();
            slots = frame.slots;
            init = frame.initialized;
        };
        const auto enter = [&](const tier2::Region& next) {
            program = &next;
            program_image(next);
            temps = program_images_[next.program_id].data();
            slot_count = next.slot_widths.size();
        };
        enter(entered);
        load_frame();
        const auto reg = [&](std::uint32_t r) -> std::uint64_t& { return r < slot_count ? slots[r] : temps[r - slot_count]; };
        // Adds the completed blocks to the run's count, under --profile to
        // the running frame's function and task (R4).
        const auto flush = [&] {
            if (done == 0) return;
            steps_ += done;
            if (limits_.profile) {
                if (scheduler_) current_task().steps += done;
                if (function_steps_.size() != image_.functions.size()) function_steps_.resize(image_.functions.size());
                function_steps_[frames_.back().function] += done;
            }
            tier_steps_.region += done;
            region_counts_.program_steps += done;
            block_plan(program->function, program->entry).region_steps += done;
            done = 0;
        };
        const auto end = [&](std::uint32_t block, bool deoptimized, std::uint64_t& counter) -> RegionOutcome {
            auto frame = frames_.back();
            frame.block = block;
            flush();
            ++counter;
            auto& ended = block_plan(frame.function, block);
            ++(deoptimized ? ended.region_deopts : ended.region_leaves);
            return {blocks, deoptimized};
        };
        const auto* code = program->code.data();
        for (;;) {
            const auto& op = code[pc++];
            switch (op.code) {
            case tier2::Code::Budget: {
#ifndef NEURA_WASM_RUNTIME
                // A checkpoint of a program that has native code (or has
                // just reached the threshold for it): the frame is canonical
                // here, so the activation ends as a Leave at this block, and
                // the dispatcher enters the native program there.
                if (tier3_ && tier3_code(*program, true)) return end(op.block, false, region_counts_.leaves);
#endif
                const auto& checkpoint = program->checkpoints[op.a];
                const auto used = steps_ + done;
                const bool steps_fit = used <= limits_.max_steps && limits_.max_steps - used >= checkpoint.steps;
#ifdef NEURA_WASM_RUNTIME
                // A kernel can charge additional steps in a helper. Its
                // resume is a checkpoint, so stop here if it used the slice.
                const auto charged = used - initial_steps;
                const bool allowed = charged <= allowance && allowance - charged >= checkpoint.steps;
#else
                const bool allowed = allowance - blocks >= checkpoint.steps;
#endif
                const bool polls_fit = !scheduler_ || checkpoint.polls == 0 ||
                                       scheduler_->polls + checkpoint.polls < limits_.task_quantum;
                if (!steps_fit || !allowed || !polls_fit) return end(op.block, true, region_counts_.budget);
                break;
            }
            case tier2::Code::Lift: {
                bool failed = false;
                const auto value = lift::evaluate(program->instructions[op.index], reg(op.a), reg(op.b), failed);
                if (failed) return end(op.block, true, region_counts_.checks);
                reg(op.dst) = value;
                if (op.flags & tier2::defines) init[op.dst] = 1;
                break;
            }
            case tier2::Code::Mask:
                reg(op.dst) = reg(op.a) & lift::mask_of(op.width);
                break;
            case tier2::Code::Move:
                reg(op.dst) = reg(op.a);
                break;
            case tier2::Code::Gather: {
                std::uint64_t value = 0;
                const auto* bits = program->gathers.data() + op.index;
                for (unsigned i = 0; i < op.width; ++i) value |= ((reg(bits[i].reg) >> bits[i].bit) & 1U) << i;
                reg(op.dst) = value;
                break;
            }
            case tier2::Code::Store:
                reg(op.dst) = reg(op.a);
                init[op.dst] = 1;
                break;
            case tier2::Code::Branch:
                pc = (reg(op.a) & 1U) != 0 ? op.target : op.other;
                break;
            case tier2::Code::Switch: {
                const auto index = reg(op.a);
                if (index >= op.width) return end(op.block, true, region_counts_.selectors);
                pc = program->operands[op.index + index];
                break;
            }
            case tier2::Code::Dispatch: {
                const auto& table = program->dispatch_tables[op.index];
                const auto tag = reg(op.a);
                const auto found = std::lower_bound(table.exits.begin(), table.exits.end(), tag,
                                                    [](const auto& entry, std::uint64_t key) { return entry.first < key; });
                const auto exit = found != table.exits.end() && found->first == tag ? found->second : table.fallback;
#ifndef NEURA_WASM_RUNTIME
                if (tier3_) tier3_record(*program, op.index, tag);
#endif
                pc = program->operands[op.other + exit];
                break;
            }
            case tier2::Code::Jump:
                done += op.flags & tier2::completes;
                blocks += op.flags & tier2::completes;
                pc = op.target;
                break;
#ifdef NEURA_WASM_RUNTIME
            case tier2::Code::CheckSlot:
                if (!init[op.a]) return end(op.block, true, region_counts_.refused);
                break;
#endif
            case tier2::Code::CheckRef: {
                const auto bits = reg(op.a);
                if (type(op.index).kind == nvr::TypeKind::Object && bits == 0 && image_.minor_version >= 2) break;
                try {
                    typed_entry(bits, op.index);
                } catch (const Fault&) {
                    return end(op.block, true, region_counts_.references);
                }
                break;
            }
            case tier2::Code::State: {
                const auto& exit = *program->exits[op.index];
                // Task operations are internal only to the Tier 3 task variant.
                if (exit.kind == nvr::ExitKind::Scheduler) return end(op.block, true, region_counts_.exits);
                std::uint64_t result;
#ifdef NEURA_WASM_RUNTIME
                if (op.width == 0 || op.width > 2 || !program_state(exit, reg(op.a), reg(op.b), result))
#endif
                {
                    auto& arguments = region_arguments_;
                    arguments.clear();
                    for (unsigned i = 0; i < op.width; ++i) arguments.push_back(reg(program->operands[op.other + i]));
                    try {
                        result = state(exit, arguments);
                    } catch (const Fault&) {
                        return end(op.block, true, region_counts_.state_traps);
                    }
                }
                if (op.dst != nvr::absent) reg(op.dst) = result;
#ifdef NEURA_WASM_RUNTIME
                if (op.flags & tier2::defines) init[op.dst] = 1;
                if (op.flags & tier2::completes) {
                    ++done;
                    ++blocks;
                    pc = op.target;
                }
#endif
                break;
            }
            case tier2::Code::Poll:
                if (scheduler_) {
                    // As poll(), with the quantum out of reach (Budget).
                    serve_dump_request_at(op.index);
                    ++scheduler_->polls;
                }
                break;
            case tier2::Code::Complete:
                ++done;
                ++blocks;
                break;
            case tier2::Code::Leave:
                done += op.flags & tier2::completes;
                blocks += op.flags & tier2::completes;
                return end(op.target, false, region_counts_.leaves);
            case tier2::Code::Deopt:
                return end(op.block, true, region_counts_.exits);
            case tier2::Code::Call: {
                // commit_exit's Call (machine.cpp): the arguments, read
                // before the assignments the Stores before this op
                // committed; the caller stays at the call block; the step;
                // push_frame, whose fault is the run's trap here; the poll.
                const auto& exit = *program->exits[op.index];
                frames_.back().block = op.block;
                ++done;
                ++blocks;
                flush();
#ifdef NEURA_WASM_RUNTIME
                // The flush charges the caller without moving its slots.
                // Leave frame limits, new call budgets, collection (which
                // roots the arguments), and arena growth to push_frame.
                const auto& called = image_.functions[op.a];
                const auto cells = frame_cells(op.a);
                if (frames_.size() < limits_.max_frames && !called.max_steps &&
                    (!scheduler_ || allocates_quietly(cells)) &&
                    frames_.try_push_program(op.a, called.frame_types.size(), op.width, exit.result_slot, exit.resume,
                        [&](unsigned i) { return reg(program->operands[op.other + i]); })) {
                    if (scheduler_) add_live_cells(cells);
                } else
#endif
                {
                    auto& arguments = region_arguments_;
                    arguments.clear();
                    for (unsigned i = 0; i < op.width; ++i) arguments.push_back(reg(program->operands[op.other + i]));
                    try {
                        push_frame(op.a, arguments, exit.result_slot, exit.resume);
                    } catch (const Fault& failure) {
                        trap(failure);
                        ++region_counts_.traps;
                        return {blocks - 1, true};
                    }
                }
                frames_.set_called_from(program);
                ++region_counts_.calls;
                if (exit.poll && scheduler_) {
                    serve_dump_request();
                    ++scheduler_->polls;
                }
                load_frame();
                const auto* callee = op.a < function_programs_.size() ? function_programs_[op.a] : nullptr;
                // A callee with native code runs there: the dispatcher enters
                // it at its first block.
                bool enters = callee != nullptr && (!callee->uses_float || float_default) &&
                              !callee->entries.empty() && callee->entries.front().block == 0;
#ifndef NEURA_WASM_RUNTIME
                enters = enters && !(tier3_ && tier3_code(*callee, false));
#endif
                if (enters) {
                    // Entry 0's checks: its early reads are parameters, which
                    // the push initialized, and the parameters fit their
                    // types; every other slot is zero and uninitialized.
                    for (const auto slot : callee->entries.front().reads) enters = enters && slot < callee->parameter_count;
                    for (std::uint32_t slot = 0; slot < callee->parameter_count && enters; ++slot) {
                        const auto width = callee->slot_widths[slot];
                        enters = width >= 64 || (slots[slot] >> width) == 0;
                    }
                }
                if (!enters) return end(0, false, region_counts_.leaves);
                enter(*callee);
                code = program->code.data();
                pc = callee->entries.front().label;
                break;
            }
            case tier2::Code::Helper: {
                // commit_exit's State case (machine.cpp): the arguments,
                // read before the assignments the Stores before this op
                // committed; the block, the step; the reference state
                // operation, whose fault is the run's trap here, the block
                // having been charged; the result slot; the resume block.
                const auto& exit = *program->exits[op.index];
#ifdef NEURA_WASM_RUNTIME
                // A single-word list append needs no argument buffer or
                // step flush if it cannot collect, grow, widen or fault.
                if (exit.operation == nvr::StateOp::AppendElement && op.width == 2 && op.dst == nvr::absent &&
                    live_cells_ < next_collection_) {
                    const auto item = heap_.find(reg(program->operands[op.other]));
                    const auto type = exit.arguments[0].type;
                    if (item && heap_.kind(item) == EntryKind::List && heap_.type(item) == type &&
                        !heap_.in_region(item) && !components_of(type) &&
                        heap_.try_append_in_place(item, reg(program->operands[op.other + 1]))) {
                        add_live_cells(1);
                        ++done;
                        ++blocks;
                        ++region_counts_.helpers;
                        pc = op.target;
                        break;
                    }
                }
                // An object starts with no initialized fields. Charge the
                // step before the allocator can request more storage.
                if (exit.operation == nvr::StateOp::AllocateObject && op.dst != nvr::absent) {
                    const auto fields = image_.layouts[exit.immediate].fields.size();
                    const auto cells = Heap::object_cells(fields);
                    if (allocates_quietly(cells)) {
                        frames_.back().block = op.block;
                        ++done;
                        ++blocks;
                        flush();
                        slots[op.dst] = insert_allocation(heap_.create_object(exit.immediate, fields), cells);
                        init[op.dst] = 1;
                        ++region_counts_.helpers;
                        pc = op.target;
                        break;
                    }
                }
#endif
                auto& arguments = region_arguments_;
                arguments.clear();
                for (unsigned i = 0; i < op.width; ++i) arguments.push_back(reg(program->operands[op.other + i]));
                frames_.back().block = op.block;
                ++done;
                ++blocks;
                flush();
                try {
                    const auto result = state(exit, arguments);
                    if (op.dst != nvr::absent) {
                        slots[op.dst] = result;
                        init[op.dst] = 1;
                    }
                } catch (const Fault& failure) {
                    trap(failure);
                    ++region_counts_.traps;
                    return {blocks - 1, true};
                }
                ++region_counts_.helpers;
                pc = op.target;
                break;
            }
            case tier2::Code::HostReady:
                // Requests leave through step(): only native code serves one
                // in place.
                pc = op.other;
                break;
            case tier2::Code::Host:
                throw std::logic_error("tier 2: a host request in the region interpreter");
            case tier2::Code::Return: {
                // commit_exit's Return for a frame that is neither the last of
                // its task nor a callback's: anything else is tier 1's.
                const auto value = op.a == nvr::absent ? 0 : reg(op.a);
                // A function with several result words (NVR 1.7) returns one
                // register per word; they are read before the frame is popped.
                std::array<std::uint64_t, 255> words;
                for (unsigned i = 1; i < op.width; ++i) words[i] = reg(program->operands[op.other + i]);
                const auto depth = frames_.size();
                bool simple = depth >= 2 && !frames_.header(depth - 1).boundary;
                if (simple && scheduler_) {
                    const auto& scopes = current_task().scopes;
                    simple = scopes.empty() || scopes.back().frame_depth != depth;
                }
                // Tier 1 validates a frame that returns with a class hook event open.
                if (simple && !frames_.hooks.empty() && frames_.hooks.back().depth >= depth) simple = false;
                if (!simple) return end(op.block, true, region_counts_.exits);
                ++done;
                ++blocks;
                flush();
                const auto header = frames_.header(depth - 1);
                if (scheduler_) remove_live_cells(frame_cells(header.function));
                // The storage regions the frame entered and did not release
                // (NVR 1.7), as commit_exit's Return releases them.
                if (!frames_.regions.empty()) release_regions_from(frames_, depth);
                frames_.pop_back();
                auto caller = frames_.back();
                if (header.return_slot != nvr::absent) {
                    caller.slots[header.return_slot] = value;
                    caller.initialized[header.return_slot] = 1;
                    for (unsigned i = 1; i < op.width; ++i) {
                        caller.slots[header.return_slot + i] = words[i];
                        caller.initialized[header.return_slot + i] = 1;
                    }
                }
                caller.block = header.return_block;
                ++region_counts_.returns;
                load_frame();
                const auto* resumed = static_cast<const tier2::Region*>(header.called_from);
                bool resume = resumed && (!resumed->uses_float || float_default);
#ifndef NEURA_WASM_RUNTIME
                resume = resume && !(tier3_ && tier3_code(*resumed, false));
#endif
                if (!resume) {
                    return end(header.return_block, false, region_counts_.leaves);
                }
                enter(*resumed);
                code = program->code.data();
                pc = program->block_labels[header.return_block];
                break;
            }
            }
        }
    }

    void flush_region_events() {
#ifndef NEURA_WASM_RUNTIME
        flush_native_events();
#endif
        if (region_counts_.entries == 0 && region_counts_.refused == 0 && region_counts_.budget == 0) return;
        // Only a decoded block has run.
        auto& events = region_events_;
        events.clear();
        for (const auto [f, b] : decoded_plans_) {
            auto& plan = function_plans_[f][b];
            if (!plan.region_steps && !plan.region_deopts && !plan.region_leaves) continue;
            events.push_back({{f, b},
                              std::exchange(plan.region_steps, 0),
                              std::exchange(plan.region_deopts, 0),
                              std::exchange(plan.region_leaves, 0)});
        }
        tier_->add_region_events(region_counts_, events);
        region_counts_ = {};
    }

#ifndef NEURA_WASM_RUNTIME
    // NEURA_TIER_CHECK=1 for regions: the region runs, then everything it
    // changed is put back (slots, initialized flags, the block, steps,
    // per-function and task steps, polls, and every heap and global write,
    // from a log), the same number of blocks run at tier 1, and the two
    // results must agree: the block reached, every slot and flag of the
    // frame, the steps and polls, and the writes to heap and global storage
    // in order with their values. Reads are covered by the slots they feed.
    // It checks a region's native code (src/jit) the same way.
    RegionOutcome checked_region(const tier2::Region& region, std::uint64_t allowance, const jit::Program* native,
                                 std::uint32_t program_entry, const tier3::Program* code = nullptr) {
        auto before = frames_.back();
        const auto function = before.function;
        const auto depth = frames_.size();
        const auto slot_count = image_.functions[function].frame_types.size();
        const std::vector<std::uint64_t> slots_before(before.slots, before.slots + slot_count);
        const std::vector<std::uint8_t> init_before(before.initialized, before.initialized + slot_count);
        const auto block_before = before.block;
        const auto steps_before = steps_;
        const auto charged_before = frames_.charged;
        const auto function_steps_before = function_steps_;
        const auto task_steps_before = scheduler_ && limits_.profile ? current_task().steps : 0;
        const auto polls_before = scheduler_ ? scheduler_->polls : 0;

        std::vector<HeapWrite> region_writes;
        heap_log_ = &region_writes;
        const auto outcome = code             ? run_native_program(*code, program_entry, allowance)
                             : region.program ? run_program(region, program_entry, allowance)
                                              : run_region(region, allowance, native);
        heap_log_ = nullptr;

        auto frame = frames_.back();
        const std::vector<std::uint64_t> slots_region(frame.slots, frame.slots + slot_count);
        const std::vector<std::uint8_t> init_region(frame.initialized, frame.initialized + slot_count);
        const auto block_region = frame.block;
        const auto steps_region = steps_;
        const auto polls_region = scheduler_ ? scheduler_->polls : 0;

        // Undo the region.
        for (auto it = region_writes.rbegin(); it != region_writes.rend(); ++it) undo_write(*it);
        std::copy(slots_before.begin(), slots_before.end(), frame.slots);
        std::copy(init_before.begin(), init_before.end(), frame.initialized);
        frame.block = block_before;
        steps_ = steps_before;
        frames_.charged = charged_before;
        function_steps_ = function_steps_before;
        if (scheduler_ && limits_.profile) current_task().steps = task_steps_before;
        if (scheduler_) scheduler_->polls = polls_before;
        tier_steps_.region -= outcome.blocks;

        // The same blocks at tier 1.
        std::vector<HeapWrite> tier1_writes;
        heap_log_ = &tier1_writes;
        std::string report;
        for (std::uint64_t k = 0; k < outcome.blocks && report.empty(); ++k) {
            if (auto event = step(tier0_workspace_.wires)) {
                report = "tier 1 produced an event after " + std::to_string(k) + " blocks";
            }
        }
        heap_log_ = nullptr;
        tier_steps_.region += outcome.blocks;
        if (report.empty() && frames_.size() != depth) report = "tier 1 left the frame";
        if (report.empty()) {
            auto after = frames_.back();
            if (after.block != block_region) {
                report = "tier 1 reached block " + std::to_string(after.block) + ", the region block " +
                         std::to_string(block_region);
            } else if (steps_ != steps_region) {
                report = "steps " + std::to_string(steps_) + " at tier 1, " + std::to_string(steps_region);
            } else if (scheduler_ && scheduler_->polls != polls_region) {
                report = "polls differ";
            } else if (tier1_writes != region_writes) {
                report = "heap writes differ (" + std::to_string(tier1_writes.size()) + " at tier 1, " +
                         std::to_string(region_writes.size()) + " in the region)";
            } else {
                for (std::size_t s = 0; s < slot_count && report.empty(); ++s) {
                    if (after.initialized[s] != init_region[s] ||
                        (after.initialized[s] && after.slots[s] != slots_region[s])) {
                        report = "slot " + std::to_string(s) + " is " + std::to_string(after.slots[s]) +
                                 " at tier 1, " + std::to_string(slots_region[s]) + " in the region";
                    }
                }
            }
        }
        if (!report.empty()) {
            std::fprintf(stderr,
                         "neura: NEURA_TIER_CHECK: a region%s differs from tier 1 in function %u (entry block %u, "
                         "%llu blocks): %s\n%s",
                         native ? " (native code)" : "", region.function, region.entry,
                         static_cast<unsigned long long>(outcome.blocks),
                         report.c_str(), tier2::describe(region).c_str());
            std::abort();
        }
        return outcome;
    }

    void undo_write(const HeapWrite& write) {
        if (write.global) {
            globals_[write.index] = write.old_value;
            global_initialized_[write.index] = write.old_initialized;
            return;
        }
        const auto item = entry(write.handle);
        if (write.field) heap_.restore_field(item, write.index, write.old_value, write.old_initialized != 0);
        else heap_.set_element(item, write.index, write.old_value);
    }
#endif
