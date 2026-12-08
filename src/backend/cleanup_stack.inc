// FunctionCompiler's exit work and generator resumption
// (docs/design/Lifetime030.md, "Exit order" and "Lowering and artifacts").
// Included by converter.cpp, inside its namespace, after the class
// definitions; cleanup_stack.hpp describes the stack.

// A return evaluates and admits its value once, moves any array it carries
// into the caller's region, then runs the exit work of every block it
// leaves, innermost first, then returns the value, which a cleanup's return
// list may have replaced through Pending.
void FunctionCompiler::return_statement(const IrNode& node) {
    if (node.operands.empty()) {
        leave_scopes(0, node.span, ExitEdge::Return);
        if (!open()) return;
        ExitSpec exit;
        exit.kind = nvr::ExitKind::Return;
        operation_at(node.span);
        close({exit});
        return;
    }
    const auto& operand = node.operands.front();
    // Two kinds of return keep the select's merge block: a hook's, whose
    // result check reads the returned node itself, and one that leaves a
    // block with cleanups (`defer`, `using`), whose code each arm would
    // otherwise repeat, with its slots.
    const bool hook = origin_.role == Role::Function && hook_owner(c_.symbol(origin_.symbol)) != no_symbol;
    if (operand.op == IrOp::SelectValue && !hook && !has_cleanup()) {
        return_arms(node, operand, {});
        return;
    }
    return_value(values(operand), operand, node);
}

// A return whose value is a select_value returns from each arm: the
// condition, then the chosen arm (an arm that is itself a select_value the
// same way, to any depth), then the return's own work as for a written
// return of that arm. Evaluation order is the select's; there is no merge
// block and no result slot. Each arm's value is fitted to the type of every
// select around it, innermost first, as the select would have fitted it.
void FunctionCompiler::return_arms(const IrNode& node, const IrNode& select, std::vector<const IrType*> fits) {
    auto condition = expression(select.operands.front());
    const auto when_true = new_block();
    const auto when_false = new_block();
    branch(condition, when_true, when_false);
    fits.insert(fits.begin(), &select.type);
    for (const auto& [block, arm] : {std::pair{when_true, &select.body.front()}, {when_false, &select.alternative.front()}}) {
        begin(block, arm->span);
        if (arm->op == IrOp::SelectValue) {
            return_arms(node, *arm, fits);
            continue;
        }
        auto value = values(*arm);
        for (const auto* type : fits) value = fit_reference(std::move(value), *type);
        return_value(std::move(value), *arm, node);
    }
}

void FunctionCompiler::return_value(Values value, const IrNode& source, const IrNode& node) {
    ExitSpec exit;
    exit.kind = nvr::ExitKind::Return;
    if (origin_.role == Role::Function) {
        value = fit_reference(std::move(value), c_.symbol(origin_.symbol).type);
        if (hook_owner(c_.symbol(origin_.symbol)) != no_symbol)
            value = normalize_hook_result(std::move(value), source, node.span);
    }
    if (result_region_slot_ != absent) {
        for (auto& word : value) spill(word);
        const auto nothing = c_.scalar(nvr::TypeKind::Void);
        for (const auto& word : value) {
            if (c_.type_at(word.type).kind == nvr::TypeKind::Array) {
                state(nvr::StateOp::MoveToRegion, 1, {resolve(word), slot_operand(result_region_slot_)},
                      nothing, node.span);
            }
        }
    }
    if (has_cleanup()) {
        // The value lives in slots while the exit work runs, so that a
        // return list can read and replace it through Pending.
        std::vector<std::uint32_t> types;
        for (const auto& word : value) types.push_back(word.type);
        const auto slot = new_slots(types);
        for (std::size_t i = 0; i < value.size(); ++i) assign(slot + static_cast<std::uint32_t>(i), value[i]);
        const auto saved = std::exchange(pending_, PendingSlots{slot, value.size()});
        leave_scopes(0, node.span, ExitEdge::Return);
        pending_ = saved;
        // A return list that returned itself has closed the path.
        if (!open()) return;
        value = slot_values(slot, value.size());
    } else if (std::ranges::any_of(exit_stack_, [](const auto& scope) {
                   return scope.token || scope.kind == ExitWorkKind::TaskScope;
               })) {
        // Commit the return value before leaving the scopes. Any array
        // result has already moved to the caller's region.
        for (auto& word : value) spill(word);
        leave_scopes(0, node.span, ExitEdge::Return);
        for (auto& word : value) word = resolve(word);
    }
    exit.arguments = std::move(value);
    operation_at(node.span);
    close({exit});
}

bool FunctionCompiler::has_cleanup(std::size_t depth) const {
    return std::any_of(exit_stack_.begin() + static_cast<std::ptrdiff_t>(depth), exit_stack_.end(),
                       [](const auto& entry) { return entry.kind == ExitWorkKind::Cleanup; });
}

// While a Cleanup's list is emitted the stack holds only the entries below
// it, so a Return in the list (a failed close) is a return edge of the
// enclosing blocks alone; the stack is then restored for the other paths.
void FunctionCompiler::leave_scopes(std::size_t depth, const Span& span, ExitEdge edge) {
    // Interned here as before the exit stack, so that the image's type
    // table keeps its order for a program whose first void is a scope's.
    c_.scalar(nvr::TypeKind::Void);
    for (auto i = exit_stack_.size(); i > depth && open(); --i) {
        const auto entry = exit_stack_[i - 1];
        if (entry.kind != ExitWorkKind::Cleanup) {
            exit_work(entry, span, edge);
            continue;
        }
        auto saved = exit_stack_;
        exit_stack_.resize(i - 1);
        exit_work(entry, span, edge);
        exit_stack_ = std::move(saved);
    }
}

void FunctionCompiler::exit_work(const ExitWork& entry, const Span& span, ExitEdge edge) {
    switch (entry.kind) {
    case ExitWorkKind::Region:
        // In the debugger's build, releasing the storage of a block that
        // falls off its end gets no position rather than the block
        // statement's header, whose line the frame would visit again. An
        // ordinary image keeps the header's position for its traps.
        release_region(entry, edge == ExitEdge::Fall && c_.debug_statements() ? Span{} : span);
        return;
    case ExitWorkKind::TaskScope:
        scheduler(nvr::SchedulerOp::ScopeExit, 0, {}, c_.scalar(nvr::TypeKind::Void), span);
        return;
    case ExitWorkKind::Cleanup: {
        const auto& node = *entry.node;
        region(edge == ExitEdge::Return && !node.alternative.empty() ? node.alternative : node.body);
        return;
    }
    }
}

// A block that allocates in a region (docs/design/Storage030.md) releases it
// after its cleanups have run and its task scope has joined.
void FunctionCompiler::release_region(const ExitWork& entry, const Span& span) {
    if (entry.token)
        state(nvr::StateOp::ReleaseRegion, 0, {*entry.token}, c_.scalar(nvr::TypeKind::Void), span);
}

Values FunctionCompiler::pending_values(const IrNode& node) {
    if (!pending_) throw Diagnostic(node.span, "a pending value outside a return's exit work").with_code("E0801");
    return slot_values(pending_->first, pending_->count);
}

// An operation the converter builds itself, with no operands yet.
static IrNode synthetic_node(IrOp op, IrType type, const Span& span) {
    IrNode node;
    node.op = op;
    node.type = std::move(type);
    node.span = span;
    return node;
}

// A generator's `$resume` (generator.resume names the field of its resume
// index) starts by comparing the index with 1 to n in ascending order and
// jumping to the block after that Yield; index 0 starts the body.
void FunctionCompiler::resume_chain() {
    const auto& function = c_.symbol(origin_.symbol);
    const auto* resume = find_attribute(function, AttributeId::GeneratorResume);
    if (!resume) return;
    resume_field_ = resume->value.symbol;
    const auto count = count_yields(c_.body(origin_.symbol));
    resume_blocks_.clear();
    for (std::size_t i = 0; i < count; ++i) resume_blocks_.push_back(new_block());
    if (count == 0) return;
    const auto& field = c_.symbol(resume_field_);
    auto receiver = synthetic_node(IrOp::Receiver, c_.symbol(field.owner).type, function.span);
    receiver.symbol = field.owner;
    auto read = synthetic_node(IrOp::Field, field.type, function.span);
    read.symbol = resume_field_;
    read.operands.push_back(std::move(receiver));
    auto index = expression(read);
    spill(index);
    const auto type = c_.type_of(field.type, function.span);
    const auto boolean = c_.scalar(nvr::TypeKind::Bool);
    for (std::size_t k = 1; k <= count; ++k) {
        // Each comparison carries its LIFT hint, as a written `==` does, so
        // that tier 2 lifts the chain and tier 3 does not leave native code
        // at it on every resume.
        const auto number = immediate(type, k);
        // The lanes first: form_of finds the index among the block's inputs.
        auto compared = bits(boolean, {equal(current().synth.circuit(), lanes(index), lanes(number))});
        auto form = binary_form("==", boolean, index, number);
        const auto same = described(std::move(compared), std::move(form));
        const auto next = new_block();
        branch(same, resume_blocks_[k - 1], next);
        begin(next, function.span);
    }
}

// `yield` has stored its value in the buffer. The Yield stores its index
// and returns true; the next `$resume` continues in the block after it.
void FunctionCompiler::yield_statement(const IrNode& node) {
    std::size_t index = 0;
    for (const char digit : node.text) index = index * 10 + static_cast<std::size_t>(digit - '0');
    if (resume_field_ == no_symbol || index == 0 || index > resume_blocks_.size())
        throw Diagnostic(node.span, "a yield outside a generator's resume function").with_code("E0801");
    const auto& field = c_.symbol(resume_field_);
    auto receiver = synthetic_node(IrOp::Receiver, c_.symbol(field.owner).type, node.span);
    receiver.symbol = field.owner;
    auto place = synthetic_node(IrOp::Field, field.type, node.span);
    place.symbol = resume_field_;
    place.operands.push_back(std::move(receiver));
    auto number = synthetic_node(IrOp::Integer, field.type, node.span);
    number.text = node.text;
    auto save = synthetic_node(IrOp::Store, {}, node.span);
    save.operands.push_back(std::move(place));
    save.operands.push_back(std::move(number));
    store(save);
    // The regions of the blocks around the yield are released before it
    // returns and entered again, into the same token slots, where the next
    // `$resume` continues: nothing in them is live across the yield (E0477),
    // and the resume chain jumps past the blocks' own EnterRegion.
    const auto nothing = c_.scalar(nvr::TypeKind::Void);
    for (auto entry = exit_stack_.rbegin(); entry != exit_stack_.rend(); ++entry)
        if (entry->kind == ExitWorkKind::Region && entry->token)
            state(nvr::StateOp::ReleaseRegion, 0, {*entry->token}, nothing, node.span);
    ExitSpec exit;
    exit.kind = nvr::ExitKind::Return;
    exit.arguments.push_back(immediate(c_.scalar(nvr::TypeKind::Bool), 1));
    operation_at(node.span);
    close({exit});
    begin(resume_blocks_[index - 1], node.span);
    for (const auto& entry : exit_stack_) {
        if (entry.kind != ExitWorkKind::Region || !entry.token) continue;
        if (entry.token->kind != Operand::Kind::Slot)
            throw Diagnostic(node.span, "a region token outside a frame slot at a yield").with_code("E0801");
        const auto token = state(nvr::StateOp::EnterRegion, 0, {}, c_.scalar(nvr::TypeKind::Unsigned, 64), node.span);
        assign(entry.token->index, token);
        // Commit the slot before an operation of the block reads it.
        const auto next = new_block();
        jump(next);
        begin(next, node.span);
    }
}
