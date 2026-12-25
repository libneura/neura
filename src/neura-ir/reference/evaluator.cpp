#include "evaluator.hpp"

#include "neura-ir/attributes.hpp"
#include "neura-ir/any.hpp"
#include "neura-ir/dispatch.hpp"
#include "neura-ir/host_binding.hpp"
#include "neura-ir/kernel_signature.hpp"
#include "neura-ir/nominal.hpp"
#include "neura-ir/reference_storage.hpp"
#include "neura-ir/tags.hpp"
#include "neura-ir/value_record.hpp"
#include "neura-ir/optional_layout.hpp"

#include "kernel_binding.hpp"

#include "float_reference.hpp"
#include "neura-ir/float.hpp"
#include <filesystem>

#include <charconv>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include <algorithm>
#include <array>
#include <bit>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <limits>
#include <span>
#include <sstream>
#include <string_view>
#include <utility>

namespace neura::reference {
namespace {

std::string qualified_name(const IrProgram& program, SymbolId id) {
    std::string name;
    for (auto current = id; current < program.symbols.size(); current = program.symbols[current].owner) {
        const auto& symbol = program.symbols[current];
        if (symbol.kind == SymbolKind::File) {
            break;
        }
        name = name.empty() ? symbol.name : symbol.name + "." + name;
    }
    return name;
}

using U64 = std::uint64_t;

struct Format {
    unsigned bits;
    bool is_signed;
};

// The evaluator keeps its own table rather than sharing the compiler's.
std::optional<Format> format_of(const IrType& type) {
    if (type.kind == TypeKind::Char) return Format{32, false};
    if (type.kind != TypeKind::Integer) {
        return {};
    }
    std::string_view name = type.name;
    if (name == "byte") return Format{8, false};
    const bool is_signed = !name.starts_with('u');
    if (!is_signed) name.remove_prefix(1);
    if (!name.starts_with("int")) return {};
    name.remove_prefix(3);
    if (name == "8") return Format{8, is_signed};
    if (name == "16") return Format{16, is_signed};
    if (name == "32" || (is_signed && name.empty())) return Format{32, is_signed};
    if (name == "64") return Format{64, is_signed};
    return {};
}

// The operators of Binary nodes, told apart once for each evaluation rather
// than by comparing the operator's text with every name.
enum class BinaryOp {
    Equal, NotEqual, Less, LessEqual, Greater, GreaterEqual, Add, Subtract, Multiply, Divide, Remainder,
    And, Or, Xor, ShiftLeft, ShiftRight, Other
};

BinaryOp binary_op(std::string_view text) {
    if (text.size() == 1) {
        switch (text[0]) {
        case '<': return BinaryOp::Less;
        case '>': return BinaryOp::Greater;
        case '+': return BinaryOp::Add;
        case '-': return BinaryOp::Subtract;
        case '*': return BinaryOp::Multiply;
        case '/': return BinaryOp::Divide;
        case '%': return BinaryOp::Remainder;
        case '&': return BinaryOp::And;
        case '|': return BinaryOp::Or;
        case '^': return BinaryOp::Xor;
        default: return BinaryOp::Other;
        }
    }
    if (text.size() != 2) return BinaryOp::Other;
    if (text[1] == '=') {
        switch (text[0]) {
        case '=': return BinaryOp::Equal;
        case '!': return BinaryOp::NotEqual;
        case '<': return BinaryOp::LessEqual;
        case '>': return BinaryOp::GreaterEqual;
        default: return BinaryOp::Other;
        }
    }
    if (text == "<<") return BinaryOp::ShiftLeft;
    if (text == ">>") return BinaryOp::ShiftRight;
    return BinaryOp::Other;
}

// An exact integer as sign and magnitude. `wide` marks a magnitude of at least
// 2^64, which no supported type can represent.
struct Exact {
    bool negative = false;
    U64 magnitude = 0;
    bool wide = false;
};

Exact normalized(Exact value) {
    if (value.magnitude == 0 && !value.wide) {
        value.negative = false;
    }
    return value;
}

Exact add(Exact a, Exact b) {
    if (a.wide || b.wide) {
        return {false, 0, true};
    }
    if (a.negative == b.negative) {
        const U64 sum = a.magnitude + b.magnitude; // Unsigned addition wraps.
        return normalized({a.negative, sum, sum < a.magnitude});
    }
    if (a.magnitude >= b.magnitude) {
        return normalized({a.negative, a.magnitude - b.magnitude, false});
    }
    return normalized({b.negative, b.magnitude - a.magnitude, false});
}

Exact negated(Exact value) {
    value.negative = !value.negative;
    return normalized(value);
}

U64 word_mask(unsigned bits) {
    return bits == 64 ? std::numeric_limits<U64>::max() : (U64{1} << bits) - 1;
}

U64 word(const Value& value) {
    return value.negative ? U64{0} - value.magnitude : value.magnitude;
}

// Forms the full 128-bit product of the magnitudes from 32-bit limbs.
Exact multiply(Exact a, Exact b) {
    constexpr U64 mask = 0xffffffffU;
    const U64 a_low = a.magnitude & mask;
    const U64 a_high = a.magnitude >> 32;
    const U64 b_low = b.magnitude & mask;
    const U64 b_high = b.magnitude >> 32;
    const U64 low_low = a_low * b_low;
    const U64 high_low = a_high * b_low;
    const U64 low_high = a_low * b_high;
    const U64 high_high = a_high * b_high;
    const U64 middle = (low_low >> 32) + (high_low & mask) + low_high;
    const U64 high = high_high + (high_low >> 32) + (middle >> 32);
    const U64 low = (middle << 32) | (low_low & mask);
    return normalized({a.negative != b.negative, low, high != 0 || a.wide || b.wide});
}

bool fits(const Exact& value, Format format) {
    if (value.wide) {
        return false;
    }
    if (!format.is_signed) {
        return !value.negative &&
               (format.bits == 64 || value.magnitude <= (U64{1} << format.bits) - 1);
    }
    const U64 limit = U64{1} << (format.bits - 1);
    return value.negative ? value.magnitude <= limit : value.magnitude < limit;
}

int compare(const Exact& a, const Exact& b) {
    if (a.negative != b.negative) {
        return a.negative ? -1 : 1;
    }
    const int order = a.magnitude < b.magnitude ? -1 : (a.magnitude > b.magnitude ? 1 : 0);
    return a.negative ? -order : order;
}

Exact exact(const Value& value) {
    return {value.negative, value.magnitude, false};
}

struct Stop {
    Status status;
    std::string reason;
    Span location;
    std::uint32_t trap_reason = 0;
    std::uint64_t exit_status = 0;
    SymbolId binding = no_symbol;
};

// Unwinds a task's interpretation when the run ended in another task. It is
// not a Stop: it carries no outcome.
struct Abandon {};

enum class Flow { Next, Return, Break, Continue };

struct Frame {
    SymbolId function = no_symbol;
    SymbolId receiver = no_symbol;
    // The object a method, constructor, or destructor runs on.
    std::optional<Value> self;
    SymbolValues locals;
    std::optional<Value> result;
    // Scopes this activation has open, innermost last (indexes into the
    // machine's scope table).
    std::vector<std::size_t> scopes;
};

} // namespace

namespace {

bool same_type(const IrType& a, const IrType& b) {
    if (a.kind != b.kind || a.symbol != b.symbol || a.name.size() != b.name.size()) return false;
    if (a.name.size() <= 8) {
        // The names of the scalar types, compared without a call.
        for (std::size_t i = 0; i < a.name.size(); ++i) {
            if (a.name[i] != b.name[i]) return false;
        }
    } else if (a.name != b.name) {
        return false;
    }
    return a.arguments.empty() ? b.arguments.empty() : a.arguments == b.arguments;
}

struct TypeHash {
    std::size_t operator()(const IrType& type) const {
        auto hash = std::hash<std::string>{}(type.name) * 31 + static_cast<std::size_t>(type.kind);
        hash = hash * 31 + type.symbol;
        for (const auto& argument : type.arguments) hash = hash * 31 + (*this)(argument);
        return hash;
    }
};

} // namespace

const IrType& ValueType::none() {
    static const auto& type = *new IrType;
    return type;
}

// The entry of a type, by content. Entries are never destroyed: values in
// static storage may outlive any order of destruction.
const ValueType::Entry* ValueType::find(const IrType& type) {
    static auto& mutex = *new std::mutex;
    static auto& entries = *new std::unordered_map<IrType, Entry, TypeHash>;
    const std::lock_guard<std::mutex> lock(mutex);
    const auto [found, added] = entries.try_emplace(type);
    if (added) {
        found->second.type = type;
        if (const auto format = format_of(type)) {
            found->second.bits = format->bits;
            found->second.is_signed = format->is_signed;
        }
    }
    return &found->second;
}

ValueType::ValueType(const IrType& type) {
    // A program's nodes give the same few types again and again. The last
    // one found at an address is used after comparing its content, because
    // another type may stand at that address by now.
    struct Seen {
        const IrType* at = nullptr;
        const Entry* entry = nullptr;
    };
    static thread_local constinit std::array<Seen, 1024> seen{};
    auto& slot = seen[(reinterpret_cast<std::uintptr_t>(&type) >> 4) * 0x9e3779b97f4a7c15U >> 54];
    if (slot.at != &type || !same_type(slot.entry->type, type)) {
        if (type == none()) return;
        slot = {&type, find(type)};
    }
    entry_ = slot.entry;
}

const std::string& ValueText::none() {
    static const auto& empty = *new std::string;
    return empty;
}

void ValueText::append(std::string_view more) {
    if (more.empty()) return;
    if (text_ && text_.use_count() == 1) {
        text_->append(more);
        return;
    }
    auto text = std::make_shared<std::string>();
    text->reserve(size() + more.size());
    text->append(str()).append(more);
    text_ = std::move(text);
}

ValuePayload::ValuePayload(std::vector<Value> values) {
    if (!values.empty()) values_ = std::make_shared<const std::vector<Value>>(std::move(values));
}

bool ValuePayload::operator==(const ValuePayload& other) const {
    if (values_ == other.values_) return true;
    return values_ && other.values_ && *values_ == *other.values_;
}

std::size_t SymbolValues::position(SymbolId id) const {
    if (table_.empty()) {
        std::size_t i = 0;
        while (i < items_.size() && items_[i].first != id) ++i;
        return i;
    }
    const auto mask = table_.size() - 1;
    for (auto at = id & mask;; at = (at + 1) & mask) {
        if (table_[at] == 0) return items_.size();
        if (items_[table_[at] - 1].first == id) return table_[at] - 1;
    }
}

void SymbolValues::index_all() {
    table_.assign(std::bit_ceil(items_.size() * 4), 0);
    const auto mask = table_.size() - 1;
    for (std::size_t i = 0; i < items_.size(); ++i) {
        auto at = items_[i].first & mask;
        while (table_[at] != 0) at = (at + 1) & mask;
        table_[at] = static_cast<std::uint32_t>(i + 1);
    }
}

const Value& SymbolValues::at(SymbolId id) const {
    const auto found = position(id);
    if (found == items_.size()) throw std::out_of_range("no value for symbol " + std::to_string(id));
    return items_[found].second;
}

Value& SymbolValues::operator[](SymbolId id) {
    const auto found = position(id);
    if (found != items_.size()) return items_[found].second;
    items_.emplace_back(id, Value{});
    if (table_.empty() ? items_.size() > scanned : items_.size() * 2 > table_.size()) {
        index_all();
    } else if (!table_.empty()) {
        const auto mask = table_.size() - 1;
        auto at = id & mask;
        while (table_[at] != 0) at = (at + 1) & mask;
        table_[at] = static_cast<std::uint32_t>(items_.size());
    }
    return items_.back().second;
}

void SymbolValues::emplace(SymbolId id, Value value) {
    if (find(id) == end()) (*this)[id] = std::move(value);
}

void SymbolValues::clear() {
    items_.clear();
    std::fill(table_.begin(), table_.end(), 0U);
}

Value bool_value(bool value) {
    static const ValueType type(IrType{TypeKind::Bool, "bool", no_symbol, {}});
    Value result;
    result.kind = Value::Kind::Bool;
    result.type = type;
    result.boolean = value;
    return result;
}

Value integer_value(const ValueType& type, bool negative, std::uint64_t magnitude) {
    Value result;
    result.kind = Value::Kind::Integer;
    result.type = type;
    result.negative = negative && magnitude != 0;
    result.magnitude = magnitude;
    return result;
}

std::string describe(const Value& value) {
    switch (value.kind) {
    case Value::Kind::Void: return "void";
    case Value::Kind::Bool: return value.boolean ? "true" : "false";
    case Value::Kind::Integer:
        return (value.negative ? "-" : "") + std::to_string(value.magnitude) + ":" + value.type->name;
    case Value::Kind::Float: {
        char buffer[32];
        std::snprintf(buffer, sizeof buffer, "0x%llx", static_cast<unsigned long long>(value.magnitude));
        return std::string(buffer) + ":" + value.type->name;
    }
    case Value::Kind::String: return '"' + value.text.str() + '"';
    case Value::Kind::Variant: {
        auto text = "variant %" + std::to_string(value.symbol);
        if (!value.payload.empty()) {
            text += "(";
            for (std::size_t i = 0; i < value.payload.size(); ++i) {
                text += (i == 0 ? "" : ", ") + describe(value.payload[i]);
            }
            text += ")";
        }
        return text;
    }
    case Value::Kind::Module: return "module %" + std::to_string(value.symbol);
    case Value::Kind::Reference: return "ref#" + std::to_string(value.handle);
    }
    return "<invalid>";
}

std::string describe(Status status) {
    switch (status) {
    case Status::Returned: return "returned";
    case Status::Trapped: return "trapped";
    case Status::Faulted: return "faulted";
    case Status::Unsupported: return "unsupported";
    case Status::LimitReached: return "limit reached";
    case Status::Exited: return "exited";
    }
    return "<invalid>";
}

std::string describe(const Outcome& outcome) {
    std::ostringstream out;
    out << describe(outcome.status);
    if (outcome.result) {
        out << ' ' << describe(*outcome.result);
    }
    if (outcome.status == Status::Exited) {
        out << " with status " << outcome.exit_status;
    }
    if (outcome.status != Status::Returned && outcome.status != Status::Exited) {
        out << " (" << outcome.reason;
        if (outcome.status == Status::Trapped) {
            out << ", reason " << outcome.trap_reason;
        }
        out << " at " << std::filesystem::path(outcome.location.file).filename().string() << ':'
            << outcome.location.line << ':' << outcome.location.column << ')';
    }
    out << ", effects [";
    for (std::size_t i = 0; i < outcome.effects.size(); ++i) {
        out << (i == 0 ? "" : ", ") << outcome.effects[i].callee << '(';
        for (std::size_t j = 0; j < outcome.effects[i].arguments.size(); ++j) {
            out << (j == 0 ? "" : ", ") << describe(outcome.effects[i].arguments[j]);
        }
        out << ')';
    }
    out << "], " << outcome.globals.size() << " global(s)";
    if (!outcome.schedule.empty()) {
        out << ", schedule [";
        for (std::size_t i = 0; i < outcome.schedule.size(); ++i) {
            out << (i == 0 ? "" : " ") << outcome.schedule[i];
        }
        out << ']';
    }
    return out.str();
}

std::string difference(const Outcome& left, const Outcome& right) {
    if (left.status != right.status) return "status differs";
    if (left.result != right.result) return "result differs";
    if (left.status != Status::Returned &&
        (left.reason != right.reason || left.trap_reason != right.trap_reason ||
         left.location.file != right.location.file || left.location.offset != right.location.offset ||
         left.location.line != right.location.line || left.location.column != right.location.column ||
         left.location.length != right.location.length)) {
        return "stop reason or location differs";
    }
    if (left.exit_status != right.exit_status) return "exit status differs";
    if (left.effects != right.effects) return "effects differ";
    if (left.schedule != right.schedule) {
        std::size_t tick = 0;
        while (tick < left.schedule.size() && tick < right.schedule.size() &&
               left.schedule[tick] == right.schedule[tick]) {
            ++tick;
        }
        return "schedules differ at tick " + std::to_string(tick) + " (" + std::to_string(left.schedule.size()) +
               " and " + std::to_string(right.schedule.size()) + " decisions)";
    }
    if (left.globals != right.globals) return "final global state differs";
    return {};
}

class Evaluator::Machine {
public:
    Machine(const IrProgram& program, Limits limits, std::map<SymbolId, Value> globals, Heap heap)
        : program_(program), limits_(limits), globals_(std::move(globals)), heap_(std::move(heap)), bodies_(program.symbols.size()) {
        for (const auto& body : program.bodies) {
            if (!bodies_.at(body.owner)) bodies_[body.owner] = &body;
            if (program.symbols.at(body.owner).kind == SymbolKind::Class) {
                for (const auto& instruction : body.instructions) {
                    if (reference_preparation(instruction) == ReferencePreparation::Field) {
                        reference_fields_[body.owner].push_back(&instruction);
                    } else {
                        field_initializers_[body.owner].push_back(&instruction);
                    }
                }
            }
        }
        for (SymbolId id = 0; id < program.symbols.size(); ++id) {
            if (program.symbols[id].kind == SymbolKind::Function) {
                functions_by_owner_[program.symbols[id].owner].push_back(id);
            }
        }
    }

    const std::map<SymbolId, Value>& globals() const { return globals_; }
    const Heap& heap() const { return heap_; }

    Outcome run_body(const IrBody& body, SymbolId receiver) {
        return guarded([&]() -> std::optional<Value> {
            Frame frame;
            frame.receiver = receiver;
            run_region(body.instructions, frame);
            return std::nullopt;
        });
    }

    Outcome call(SymbolId function, const std::vector<Value>& arguments) {
        return guarded([&]() -> std::optional<Value> {
            return invoke(function, no_symbol, arguments, symbol(function).span);
        });
    }

    Outcome call_entry(SymbolId function) {
        return guarded([&]() -> std::optional<Value> {
            const auto& parameters = symbol(function).parameters;
            if (parameters.size() != 1) {
                throw Stop{Status::Unsupported, "an entry that does not take one argument list", symbol(function).span};
            }
            heap_.entries.push_back({HeapEntry::Kind::Array, no_symbol, {}, {}, 0, false, 0});
            Value empty;
            empty.kind = Value::Kind::Reference;
            empty.type = symbol(parameters.front()).type;
            empty.handle = heap_.entries.size() - 1;
            return invoke(function, no_symbol, {empty}, symbol(function).span);
        });
    }

    Outcome evaluate_closed(const IrNode& expression) {
        return guarded([&]() -> std::optional<Value> {
            Frame frame;
            auto result = evaluate(expression, frame);
            if (limits_.bindings) *limits_.bindings = {frame.locals.begin(), frame.locals.end()};
            return result;
        });
    }

private:
    const IrProgram& program_;
    Limits limits_;
    std::map<SymbolId, Value> globals_;
    Heap heap_;
    // By symbol; null without a body.
    std::vector<const IrBody*> bodies_;
    std::map<SymbolId, std::vector<const IrNode*>> field_initializers_;
    std::map<SymbolId, std::vector<const IrNode*>> reference_fields_;
    std::map<SymbolId, std::vector<SymbolId>> functions_by_owner_;
    std::vector<Effect> effects_;
    static constexpr std::size_t nil_handle = std::numeric_limits<std::size_t>::max();
    U64 identities_ = 0;
    mutable std::map<std::pair<SymbolId, std::string>, SymbolId> members_;
    mutable std::unordered_map<SymbolId, std::size_t> variant_positions_;
    std::size_t spent_ = 0;
    // The emptied locals of calls that returned, for the storage of the next.
    std::vector<SymbolValues> spare_locals_;
    std::size_t cells_ = 0;
    std::vector<std::pair<SymbolId, Span>> stack_;

    void allocate(const IrNode& node, U64 count) {
        if (!limits_.cells) return;
        if (count > *limits_.cells - cells_)
            throw Stop{Status::LimitReached, "compile-time heap cell budget exhausted", node.span};
        cells_ += count;
    }
    std::size_t depth_ = 0;

    const IrSymbol& symbol(SymbolId id) const { return program_.symbols.at(id); }

    // A variant's tag: its position among its enum's variants.
    std::size_t variant_position(SymbolId variant) const {
        if (const auto found = variant_positions_.find(variant); found != variant_positions_.end()) return found->second;
        const auto owner = symbol(variant).owner;
        std::size_t position = 0;
        for (SymbolId id = 0; id < variant; ++id) {
            if (symbol(id).kind == SymbolKind::Variant && symbol(id).owner == owner) ++position;
        }
        variant_positions_.emplace(variant, position);
        return position;
    }

    // ---- Reference scheduler (Concurrency.md section 10.2) ----
    //
    // One thread per started task; `turn_` names the task allowed to run and
    // every other thread waits on its own condition variable. All scheduler
    // state is touched only by the task holding the turn, and each hand-off
    // goes through `mutex_`, which orders the memory.

    enum class TaskState { Runnable, Running, Joining, Leaving, Finished };

    struct TaskRecord {
        std::uint64_t id = 0;
        std::uint64_t parent = 0;
        // Index in scopes_ of the scope that owns this task.
        std::size_t scope = 0;
        // A discarded spawn has no handle and keeps no result.
        bool handle = true;
        bool started = false;
        TaskState state = TaskState::Runnable;
        std::uint64_t waiting_for = 0;
        std::size_t leaving = 0;
        std::optional<Value> result;
        Value function;
        SymbolId method = no_symbol;
        Span site;
        std::condition_variable wake;
    };

    struct ScopeRecord {
        std::uint64_t owner = 0;
        bool open = true;
        std::size_t live = 0;
    };

    std::mutex mutex_;
    bool ended_ = false;
    std::uint64_t turn_ = 0;
    std::uint64_t current_ = 0;
    std::uint64_t next_task_ = 1;
    std::size_t live_tasks_ = 1;
    std::size_t polls_ = 0;
    std::deque<std::uint64_t> runnable_;
    std::map<std::uint64_t, std::unique_ptr<TaskRecord>> tasks_;
    std::vector<ScopeRecord> scopes_;
    std::map<std::uint64_t, std::thread> threads_;
    std::vector<std::uint64_t> finished_threads_;
    std::vector<std::uint64_t> schedule_;
    std::optional<Stop> stop_;

    void reset_scheduler() {
        ended_ = false;
        turn_ = current_ = 0;
        next_task_ = 1;
        live_tasks_ = 1;
        polls_ = 0;
        runnable_.clear();
        tasks_.clear();
        scopes_.clear();
        threads_.clear();
        finished_threads_.clear();
        schedule_.clear();
        stop_.reset();
        auto root = std::make_unique<TaskRecord>();
        root->state = TaskState::Running;
        root->started = true;
        tasks_.emplace(0, std::move(root));
    }

    TaskRecord& task(std::uint64_t id) { return *tasks_.at(id); }

    // Ends the run: no task runs again, and every waiting thread unwinds.
    // Called with the lock held by the task that stopped.
    void end_run(const std::lock_guard<std::mutex>&) {
        ended_ = true;
        for (auto& [id, record] : tasks_) record->wake.notify_all();
    }

    // Takes the front of the runnable queue as the next task (one tick) and
    // hands it the turn, starting its thread on its first turn. The caller
    // then waits for its own turn or leaves.
    void choose_next() {
        if (runnable_.empty()) {
            throw Stop{Status::Faulted, "deadlock: all tasks are parked", {}};
        }
        const auto next = runnable_.front();
        runnable_.pop_front();
        schedule_.push_back(next);
        polls_ = 0;
        turn_ = current_ = next;
        auto& record = task(next);
        record.state = TaskState::Running;
        if (!record.started) {
            record.started = true;
            threads_.emplace(next, std::thread([this, &record] { run_task(record); }));
        } else {
            record.wake.notify_one();
        }
    }

    void await_turn(std::unique_lock<std::mutex>& lock, TaskRecord& me) {
        me.wake.wait(lock, [&] { return ended_ || turn_ == me.id; });
        if (ended_) throw Abandon{};
    }

    // Joins the threads of finished tasks. Each has already handed over its
    // turn, so this waits at most for the thread to leave its function.
    void reap() {
        std::vector<std::thread> done;
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            for (const auto id : finished_threads_) {
                done.push_back(std::move(threads_.at(id)));
                threads_.erase(id);
            }
            finished_threads_.clear();
        }
        for (auto& thread : done) thread.join();
    }

    // The running task stops running until it is chosen again. The caller has
    // set its state and, for a yield, put it on the queue.
    void suspend(TaskRecord& me) {
        const auto depth = depth_;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            choose_next();
            await_turn(lock, me);
        }
        depth_ = depth;
        reap();
    }

    void run_task(TaskRecord& me) {
        try {
            {
                std::unique_lock<std::mutex> lock(mutex_);
                await_turn(lock, me);
            }
            depth_ = 0;
            reap();
            auto result = invoke(me.method, no_symbol, {}, me.site, me.function);
            finish_task(me, std::move(result));
        } catch (const Abandon&) {
        } catch (const Stop& stop) {
            const std::lock_guard<std::mutex> lock(mutex_);
            if (!stop_) stop_ = stop;
            end_run(lock);
        } catch (const std::exception& error) {
            const std::lock_guard<std::mutex> lock(mutex_);
            if (!stop_) stop_ = Stop{Status::Unsupported, std::string("internal error: ") + error.what(), me.site};
            end_run(lock);
        }
    }

    void finish_task(TaskRecord& me, Value result) {
        const std::lock_guard<std::mutex> lock(mutex_);
        me.state = TaskState::Finished;
        if (me.handle) me.result = std::move(result);
        --live_tasks_;
        auto& scope = scopes_.at(me.scope);
        --scope.live;
        auto& parent = task(me.parent);
        if (parent.state == TaskState::Joining && parent.waiting_for == me.id) {
            parent.state = TaskState::Runnable;
            runnable_.push_back(parent.id);
        } else if (parent.state == TaskState::Leaving && parent.leaving == me.scope && scope.live == 0) {
            parent.state = TaskState::Runnable;
            runnable_.push_back(parent.id);
        }
        finished_threads_.push_back(me.id);
        choose_next();
    }

    // A poll counts one toward the running task's quantum. A task that has
    // spent it goes to the back of the queue when another task is runnable.
    void poll() {
        if (++polls_ < limits_.quantum) return;
        if (runnable_.empty()) {
            polls_ = 0;
            return;
        }
        auto& me = task(current_);
        me.state = TaskState::Runnable;
        runnable_.push_back(me.id);
        suspend(me);
    }

    Value spawn_task(const IrNode& node, Frame& frame, bool handle) {
        const auto function = evaluate(node.operands.at(0), frame);
        if (node.operands.front().op != IrOp::Allocate || function.kind != Value::Kind::Reference) {
            unsupported(node, "a spawn whose operand is not the allocation of a capture layout");
        }
        if (frame.scopes.empty()) {
            fault(node, "invalid task operation: spawn outside a task scope of its function");
        }
        if (live_tasks_ + 1 > limits_.max_tasks) {
            throw Stop{Status::LimitReached, "task limit", node.span};
        }
        const auto method = own_member(object(function, node).cls, "$invoke");
        if (method == no_symbol || !symbol(method).has_body) {
            unsupported(node, "a spawned function value without a body");
        }
        auto record = std::make_unique<TaskRecord>();
        record->id = next_task_++;
        record->parent = current_;
        record->scope = frame.scopes.back();
        record->handle = handle;
        record->function = function;
        record->method = method;
        record->site = node.span;
        const auto id = integer_value(node.type, false, record->id);
        ++scopes_.at(record->scope).live;
        ++live_tasks_;
        runnable_.push_back(record->id);
        tasks_.emplace(record->id, std::move(record));
        return id;
    }

    // The record behind a task number, if the current task may use it: only
    // the task that owns the scope, and only while the scope is open.
    TaskRecord& owned_task(const Value& id, const IrNode& node) {
        const auto found = id.kind == Value::Kind::Integer && !id.negative ? tasks_.find(id.magnitude) : tasks_.end();
        if (found == tasks_.end() || found->first == 0 || !found->second->handle) {
            fault(node, "invalid task operation: unknown task handle");
        }
        const auto& scope = scopes_.at(found->second->scope);
        if (!scope.open || scope.owner != current_) {
            fault(node, "invalid task operation: task handle is outside its owning scope");
        }
        return *found->second;
    }

    // Every exit from a scope's body waits for the tasks it owns, then closes
    // the scope and, with it, their handles.
    void close_scope(Frame& frame) {
        const auto index = frame.scopes.back();
        if (scopes_.at(index).live > 0) {
            auto& me = task(current_);
            me.state = TaskState::Leaving;
            me.leaving = index;
            suspend(me);
        }
        scopes_.at(index).open = false;
        frame.scopes.pop_back();
    }

    // Stops every task and joins every thread.
    void shut_down() {
        std::map<std::uint64_t, std::thread> threads;
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            end_run(lock);
            threads.swap(threads_);
        }
        for (auto& [id, thread] : threads) {
            if (thread.joinable()) thread.join();
        }
    }

    template <typename Run>
    Outcome guarded(Run run) {
        effects_.clear();
        spent_ = 0;
        depth_ = 0;
        reset_scheduler();
        Outcome outcome;
        try {
            outcome.result = run();
        } catch (const Stop& stop) {
            const std::lock_guard<std::mutex> lock(mutex_);
            if (!stop_) stop_ = stop;
        } catch (const Abandon&) {
            // Another task ended the run.
        } catch (...) {
            shut_down();
            throw;
        }
        shut_down();
        if (stop_) {
            outcome.result.reset();
            outcome.status = stop_->status;
            outcome.reason = stop_->reason;
            outcome.trap_reason = stop_->trap_reason;
            outcome.location = stop_->location;
            outcome.exit_status = stop_->exit_status;
            outcome.binding = stop_->binding;
        }
        outcome.stack = stack_;
        outcome.steps = spent_;
        outcome.effects = effects_;
        outcome.globals = globals_;
        outcome.schedule = schedule_;
        return outcome;
    }

    [[noreturn]] static void unsupported(const IrNode& node, std::string reason) {
        throw Stop{Status::Unsupported, std::move(reason), node.span};
    }

    [[noreturn]] static void trap(const IrNode& node, std::uint32_t reason, std::string description) {
        throw Stop{Status::Trapped, std::move(description), node.span, reason};
    }

    // At compile time the message carries NVM's detail, so the error and
    // the run-time trap read the same (src/nvm/machine.cpp).
    std::string bounds_failure(U64 index, std::size_t length) const {
        if (!limits_.cells) return "index out of bounds";
        return "index out of bounds: index " + std::to_string(index) + " for length " + std::to_string(length);
    }

    [[noreturn]] static void fault(const IrNode& node, std::string description) {
        throw Stop{Status::Faulted, std::move(description), node.span};
    }

    void spend(const Span& where) {
        if (limits_.cells && spent_ >= limits_.budget)
            throw Stop{Status::LimitReached, "compile-time step budget exhausted", where};
        if (++spent_ > limits_.budget) {
            throw Stop{Status::LimitReached, "loop and call budget exhausted", where};
        }
    }

    Value invoke(SymbolId function, SymbolId receiver, std::vector<Value> arguments, const Span& site,
                 std::optional<Value> self = std::nullopt, const IrNode* call = nullptr) {
        if (limits_.cells) stack_.emplace_back(function, site);
        if (limits_.refuse_step_limited) {
            if (const auto limit = call_step_limit(program_, function))
                throw Stop{Status::Unsupported, "'" + symbol(function).name + "' runs under .MaxSteps(steps: " +
                                                    std::to_string(limit) + "), a per-call limit of run-time machine "
                                                    "steps that compile-time evaluation does not count", site};
        }
        spend(site);
        if (depth_ >= limits_.depth) {
            throw Stop{Status::LimitReached, "call depth limit", site};
        }
        if (limits_.cells) {
            const auto file = source_file(program_, function);
            if (file != no_symbol && limits_.descriptor) {
                const auto& path = symbol(file).library_path;
                const auto& name = symbol(function).name;
                const bool model = path == "std/reflect/internal/model.nra";
                const bool types = path == "std/reflect/type/type-descriptor.nra";
                if ((types && (name == "of" || name == "of_value" || name == "of_ordinal")) ||
                    (model && (name == "descriptor" || name == "count") &&
                     symbol(symbol(function).owner).kind == SymbolKind::Module)) {
                    int ordinal = -1;
                    const IrType* subject = nullptr;
                    if (name == "of" || name == "of_value") {
                        if (!call || call->type_arguments.size() != 1)
                            throw Stop{Status::Unsupported, "missing reflected type", site};
                        subject = &call->type_arguments.front();
                        if (name == "of_value" && subject->kind == TypeKind::Object &&
                            !arguments.empty() && arguments.front().kind == Value::Kind::Reference) {
                            const auto cls = object(arguments.front(), *call).cls;
                            if (cls != subject->symbol) subject = &symbol(cls).type;
                        }
                    } else if (name != "count") {
                        if (arguments.empty() || arguments.front().negative || arguments.front().magnitude > 2147483647)
                            throw Stop{Status::Trapped, "invalid descriptor ordinal", site};
                        ordinal = static_cast<int>(arguments.front().magnitude);
                    }
                    Frame local;
                    auto result = evaluate(limits_.descriptor(subject, ordinal, site), local);
                    stack_.pop_back();
                    return result;
                }
            }
            if (file != no_symbol && symbol(file).library_path == "std/comptime.nra" && arguments.size() == 1) {
                const auto& name = symbol(function).name;
                if (limits_.embed && (name == "embed_text" || name == "embed_bytes")) {
                    Frame local;
                    auto result = evaluate(limits_.embed(function, arguments.front().text, site), local);
                    stack_.pop_back();
                    return result;
                }
                if (name == "error") throw Stop{Status::Trapped, arguments.front().text, site};
                if (name == "warning" || name == "note") {
                    auto message = Diagnostic::warning(limits_.context, "comptime-" + name, arguments.front().text);
                    if (name == "note") message.edit().severity = Severity::Note;
                    // A deep stack keeps its outermost and innermost frames,
                    // as lowering's errors do (fold).
                    constexpr std::size_t kept = 4;
                    for (std::size_t i = 0; i < stack_.size(); ++i) {
                        if (stack_.size() > 2 * kept + 1 && i == kept) {
                            message.note(std::to_string(stack_.size() - 2 * kept) +
                                         " more frames of the evaluation stack are not shown");
                            i = stack_.size() - kept - 1;
                            continue;
                        }
                        message.label(stack_[i].second, "while evaluating " + symbol(stack_[i].first).name);
                    }
                    report_warning(std::move(message));
                    stack_.pop_back();
                    return {};
                }
            }
        }
        const auto* const body = function < bodies_.size() ? bodies_[function] : nullptr;
        if (!body) {
            throw Stop{Status::Unsupported, "call to " + qualified_name(program_, function) + " without a body", site};
        }
        Frame frame;
        frame.function = function;
        frame.receiver = receiver;
        frame.self = std::move(self);
        if (!spare_locals_.empty()) {
            frame.locals = std::move(spare_locals_.back());
            spare_locals_.pop_back();
        }
        const auto& parameters = symbol(function).parameters;
        if (parameters.size() != arguments.size()) {
            throw Stop{Status::Unsupported, "argument count mismatch", site};
        }
        for (std::size_t i = 0; i < parameters.size(); ++i) {
            frame.locals[parameters[i]] = std::move(arguments[i]);
        }
        ++depth_;
        if (limits_.cells && call && !symbol(function).generics.empty()) {
            const auto& parameters = symbol(function).generics;
            if (parameters.size() != call->type_arguments.size())
                throw Stop{Status::Unsupported, "incomplete generic call at compile time", site};
            auto code = body->instructions;
            const auto specialize = [&](auto&& visit, IrNode& operation) -> void {
                operation.type = substitute_type(std::move(operation.type), parameters, call->type_arguments);
                for (auto& t : operation.type_arguments)
                    t = substitute_type(std::move(t), parameters, call->type_arguments);
                for (auto* region : {&operation.operands, &operation.body, &operation.alternative})
                    for (auto& child : *region) visit(visit, child);
            };
            for (auto& operation : code) specialize(specialize, operation);
            run_region(code, frame);
        } else {
            run_region(body->instructions, frame);
        }
        --depth_;
        frame.locals.clear();
        spare_locals_.push_back(std::move(frame.locals));
        if (limits_.cells) {
            stack_.pop_back();
            // A forwarded type result keeps the original table owner.
            if (frame.result && frame.result->symbol == no_symbol &&
                has_attribute(symbol(function), AttributeId::ComptimeTypes))
                frame.result->symbol = function;
        }
        return std::move(frame.result).value_or(Value{});
    }

    // The implementation a call on `module` selects for `target`: the first
    // function in the module or its bases that is `target` or overrides it.
    SymbolId dispatch(SymbolId target, SymbolId module) const {
        std::size_t steps = 0;
        for (auto scope = module; scope < program_.symbols.size() && steps++ < program_.symbols.size();
             scope = symbol(scope).base) {
            const auto found = functions_by_owner_.find(scope);
            if (found == functions_by_owner_.end()) {
                continue;
            }
            for (const auto candidate : found->second) {
                for (auto current = candidate; current < program_.symbols.size(); current = symbol(current).overrides) {
                    if (current == target) {
                        return candidate;
                    }
                }
            }
        }
        return target;
    }

    // A Cleanup (docs/design/Lifetime030.md) is registered where it stands;
    // however the region is left, the registered lists run last first: a
    // return runs the return list when there is one, reading and assigning
    // the returned value as Pending. A list that returns makes the rest of
    // the exit a return.
    Flow run_region(const std::vector<IrNode>& region, Frame& frame) {
        std::vector<const IrNode*> cleanups;
        auto flow = Flow::Next;
        for (const auto& statement : region) {
            if (statement.op == IrOp::Cleanup) {
                cleanups.push_back(&statement);
                continue;
            }
            flow = run_statement(statement, frame);
            if (flow != Flow::Next) break;
        }
        for (auto cleanup = cleanups.rbegin(); cleanup != cleanups.rend(); ++cleanup) {
            const auto& node = **cleanup;
            const auto& list = flow == Flow::Return && !node.alternative.empty() ? node.alternative : node.body;
            if (run_region(list, frame) == Flow::Return) flow = Flow::Return;
        }
        return flow;
    }

    // A `return`, `break` or `continue` inside a scoped value, as the
    // lowering of `?` writes one, leaves the statement that evaluates the
    // value: the scoped value throws it and that statement returns it.
    struct ScopedExit {
        Flow flow;
    };

    Flow run_statement(const IrNode& node, Frame& frame) {
        try {
            return run_statement_once(node, frame);
        } catch (const ScopedExit& exit) {
            return exit.flow;
        }
    }

    // Stores `text = text + ...` of a local by extending its text, so that a
    // loop that builds a text does not copy all of it each time around. Only
    // for parts that just read: the order of the reads is not observable.
    // False when the store has to run in full.
    bool append_in_place(SymbolId local, const IrNode& value, Frame& frame) {
        if (limits_.cells || value.operands.size() < 2) return false;
        if (value.op != IrOp::ConcatText && (value.op != IrOp::Binary || value.text != "+")) return false;
        const auto reads_local = [&](const IrNode& node) { return node.op == IrOp::Load && node.symbol == local; };
        if (!reads_local(value.operands.front())) return false;
        const auto parts = std::span(value.operands).subspan(1);
        for (const auto& part : parts) {
            if (!only_reads(part) || reads_local(part)) return false;
        }
        const auto found = frame.locals.find(local);
        if (found == frame.locals.end() || found->second.kind != Value::Kind::String) return false;
        std::string added;
        for (const auto& part : parts) {
            Value held;
            const auto& item = read(part, frame, held);
            if (item.kind != Value::Kind::String) return false;
            added += item.text.str();
        }
        auto& text = found->second.text;
        if (text.size() + added.size() > 0x7fffffffU) return false;
        text.append(added);
        return true;
    }

    Flow run_statement_once(const IrNode& node, Frame& frame) {
        if (limits_.cells) {
            spend(node.span);
            if (node.op == IrOp::TaskScope) unsupported(node, "task scope at compile time");
        }
        switch (node.op) {
        case IrOp::Initialize: {
            // NeuraIR 1.10: a deferred `last` local has no value until its
            // first store, and the declaration does not reset it.
            if (is_deferred_initialize(node)) return Flow::Next;
            auto value = evaluate(node.operands.at(0), frame);
            const auto kind = symbol(node.symbol).kind;
            if (kind == SymbolKind::Local) {
                frame.locals[node.symbol] = std::move(value);
            } else if (kind == SymbolKind::Global) {
                globals_[node.symbol] = std::move(value);
            } else {
                object(*frame.self, node).fields[node.symbol] = std::move(value);
            }
            return Flow::Next;
        }
        case IrOp::Store: {
            const auto& destination = node.operands.at(0);
            if (destination.op == IrOp::Field) {
                // The receiver is evaluated before the stored value.
                const auto receiver = evaluate(destination.operands.at(0), frame);
                auto value = evaluate(node.operands.at(1), frame);
                object(receiver, node).fields[destination.symbol] = std::move(value);
                return Flow::Next;
            }
            if (destination.op == IrOp::Index) {
                const auto collection = evaluate(destination.operands.at(0), frame);
                const auto index = evaluate(destination.operands.at(1), frame);
                auto value = evaluate(node.operands.at(1), frame);
                auto& entry = collection_entry(collection, node);
                entry.elements[element_index(entry, index, destination)] = std::move(value);
                return Flow::Next;
            }
            if (destination.op == IrOp::Pending) {
                frame.result = evaluate(node.operands.at(1), frame);
                return Flow::Next;
            }
            if (destination.op != IrOp::Load) {
                unsupported(destination, "store destination");
            }
            const bool global = symbol(destination.symbol).kind == SymbolKind::Global;
            if (global && limits_.cells) unsupported(node, "write to a run-time global at compile time");
            if (global) {
                evaluate_global_qualifier(destination, frame);
            }
            if (!global && append_in_place(destination.symbol, node.operands.at(1), frame)) return Flow::Next;
            auto value = evaluate(node.operands.at(1), frame);
            (global ? globals_[destination.symbol] : frame.locals[destination.symbol]) = std::move(value);
            return Flow::Next;
        }
        case IrOp::Discard:
            if (node.operands.at(0).op == IrOp::Spawn) {
                // The task has no handle: nothing can join it.
                spawn_task(node.operands.at(0), frame, false);
                return Flow::Next;
            }
            evaluate(node.operands.at(0), frame);
            return Flow::Next;
        case IrOp::TaskScope: {
            scopes_.push_back({current_, true, 0});
            frame.scopes.push_back(scopes_.size() - 1);
            // Falling off the end, return (its value already evaluated),
            // break, and continue all leave through the same wait.
            const auto flow = run_region(node.body, frame);
            close_scope(frame);
            return flow;
        }
        case IrOp::Block:
            return run_region(node.body, frame);
        case IrOp::Branch:
            return run_region(condition(node.operands.at(0), frame) ? node.body : node.alternative, frame);
        case IrOp::Loop:
            while (condition(node.operands.at(0), frame)) {
                spend(node.span);
                const auto flow = run_region(node.body, frame);
                if (flow == Flow::Return) {
                    return flow;
                }
                if (flow == Flow::Break) {
                    break;
                }
                // The latch runs after the body completes or continues.
                run_region(node.alternative, frame);
                if (node.poll) poll();
            }
            return Flow::Next;
        case IrOp::Fail:
            trap(node, 5, "collection modified during iteration");
        case IrOp::TrapMessage:
            trap(node, 3, evaluate(node.operands.at(0), frame).text);
        case IrOp::Destroy: {
            const auto target = evaluate(node.operands.at(0), frame);
            const auto cls = object(target, node).cls;
            destruct(cls, target, node.span);
            object(target, node).freed = true;
            return Flow::Next;
        }
        case IrOp::Return:
            if (!node.operands.empty()) {
                frame.result = evaluate(node.operands.front(), frame);
            }
            return Flow::Return;
        case IrOp::Break:
            return Flow::Break;
        case IrOp::Continue:
            return Flow::Continue;
        default:
            unsupported(node, "statement operation");
        }
    }

    bool condition(const IrNode& node, Frame& frame) {
        Value held;
        const auto& value = read(node, frame, held);
        if (value.kind != Value::Kind::Bool) {
            unsupported(node, "non-bool condition");
        }
        return value.boolean;
    }

    Value module_value(SymbolId module) const {
        Value result;
        result.kind = Value::Kind::Module;
        result.type = symbol(module).type;
        result.symbol = module;
        return result;
    }

    void evaluate_global_qualifier(const IrNode& load, Frame& frame) {
        if (load.operands.empty()) {
            return;
        }
        const auto receiver = evaluate(load.operands.front(), frame);
        if (load.operands.front().type.kind != TypeKind::Module) return;
        if (receiver.kind != Value::Kind::Module || receiver.symbol != symbol(load.symbol).owner) {
            unsupported(load, "global accessed through another module");
        }
    }

    Value literal(const IrNode& node) const {
        std::string_view text = node.text;
        const bool negative = text.starts_with('-');
        if (negative) {
            text.remove_prefix(1);
        }
        U64 magnitude = 0;
        for (const char digit : text) {
            const auto d = static_cast<U64>(digit - '0');
            if (digit < '0' || digit > '9' || magnitude > (std::numeric_limits<U64>::max() - d) / 10) {
                unsupported(node, "malformed integer literal");
            }
            magnitude = magnitude * 10 + d;
        }
        return integer_value(node.type, negative, magnitude);
    }

    std::vector<Value> arguments(const IrNode& node, std::size_t first, Frame& frame) {
        std::vector<Value> values;
        for (std::size_t i = first; i < node.operands.size(); ++i) {
            values.push_back(evaluate(node.operands[i], frame));
        }
        return values;
    }

    // Whether evaluating `node` only reads a literal or a local: it changes
    // no local, field, or global.
    bool only_reads(const IrNode& node) const {
        switch (node.op) {
        case IrOp::Boolean:
        case IrOp::Integer:
        case IrOp::String:
        case IrOp::Nil: return true;
        case IrOp::Load: return symbol(node.symbol).kind != SymbolKind::Global;
        default: return false;
        }
    }

    // Evaluates `node` to be read at once: a local or the receiver is given
    // where it stands instead of as a copy, anything else through `held`.
    // The result is good until the next evaluation that is not only_reads.
    const Value& read(const IrNode& node, Frame& frame, Value& held) {
        if (node.op == IrOp::Load) {
            // Only a local or parameter stands in the locals.
            if (const auto found = frame.locals.find(node.symbol); found != frame.locals.end()) {
                if (limits_.cells) spend(node.span);
                return found->second;
            }
        } else if (node.op == IrOp::Receiver && frame.self && symbol(node.symbol).kind != SymbolKind::Module) {
            if (limits_.cells) spend(node.span);
            return *frame.self;
        }
        held = evaluate(node, frame);
        return held;
    }

    // As `read`, for a value that is still read after `next` was evaluated.
    const Value& read_before(const IrNode& next, const IrNode& node, Frame& frame, Value& held) {
        if (only_reads(next)) return read(node, frame, held);
        held = evaluate(node, frame);
        return held;
    }

    Value evaluate(const IrNode& node, Frame& frame) {
        if (limits_.cells) [[unlikely]] {
            spend(node.span);
            // Comptime.md, Determinism: the operations compile-time code
            // may not perform, named as the user wrote them.
            if (node.op == IrOp::Spawn || node.op == IrOp::SchedulerCall)
                unsupported(node, "tasks and scheduler operations are not available at compile time");
            if (node.op == IrOp::ClassHash || node.op == IrOp::ClassText)
                unsupported(node, "object identity is not available at compile time");
            if (node.op == IrOp::CallClosure || node.op == IrOp::MakeClosure)
                unsupported(node, "a function value is not available at compile time");
        }
        // The common operations have functions of their own: in one function
        // with the others, each evaluation would pay for the frame of all.
        switch (node.op) {
        case IrOp::Boolean: return bool_value(node.text == "true");
        case IrOp::Integer: return literal(node);
        case IrOp::Binary: return evaluate_binary(node, frame);
        case IrOp::Convert: return evaluate_convert(node, frame);
        case IrOp::Unary: return evaluate_unary(node, frame);
        case IrOp::Index: return evaluate_index(node, frame);
        case IrOp::Field: return evaluate_field(node, frame);
        case IrOp::Length: return evaluate_length(node, frame);
        case IrOp::TextLength: return evaluate_text_length(node, frame);
        case IrOp::TextByteAt: return evaluate_text_byte_at(node, frame);
        case IrOp::Call: return evaluate_call(node, frame);
        case IrOp::VirtualCall: return evaluate_virtual_call(node, frame);
        case IrOp::ShortCircuit: return evaluate_short_circuit(node, frame);
        case IrOp::Load: return evaluate_load(node, frame);
        default: return evaluate_other(node, frame);
        }
    }

    Value evaluate_binary(const IrNode& node, Frame& frame) {
        Value held_left, held_right;
        const auto& left = read_before(node.operands.at(1), node.operands.at(0), frame, held_left);
        const auto& right = read(node.operands.at(1), frame, held_right);
        return binary(node, left, right);
    }

    Value evaluate_convert(const IrNode& node, Frame& frame) {
        Value held;
        return convert(node, read(node.operands.at(0), frame, held));
    }

    Value evaluate_unary(const IrNode& node, Frame& frame) {
        Value held;
        return unary(node, read(node.operands.at(0), frame, held));
    }

    Value evaluate_index(const IrNode& node, Frame& frame) {
        Value held, held_index;
        const auto& collection = read_before(node.operands.at(1), node.operands.at(0), frame, held);
        const auto& index = read(node.operands.at(1), frame, held_index);
        auto& entry = collection_entry(collection, node);
        return entry.elements[element_index(entry, index, node)];
    }

    Value evaluate_field(const IrNode& node, Frame& frame) {
        Value held;
        const auto& receiver = read(node.operands.at(0), frame, held);
        auto& entry = object(receiver, node);
        const auto found = entry.fields.find(node.symbol);
        if (found == entry.fields.end()) {
            fault(node, "read of an uninitialized field");
        }
        return found->second;
    }

    Value evaluate_length(const IrNode& node, Frame& frame) {
        Value held;
        const auto& collection = read(node.operands.at(0), frame, held);
        return integer_value(node.type, false, collection_entry(collection, node).elements.size());
    }

    Value evaluate_text_length(const IrNode& node, Frame& frame) {
        Value held;
        const auto& text = read(node.operands.at(0), frame, held);
        return integer_value(node.type, false, text.text.size());
    }

    Value evaluate_text_byte_at(const IrNode& node, Frame& frame) {
        Value held, held_index;
        const auto& text = read_before(node.operands.at(1), node.operands.at(0), frame, held);
        const auto& index = read(node.operands.at(1), frame, held_index);
        if (index.negative) trap(node, 2, "negative index");
        if (index.magnitude >= text.text.size()) fault(node, bounds_failure(index.magnitude, text.text.size()));
        return integer_value(node.type, false, static_cast<unsigned char>(text.text.str()[index.magnitude]));
    }

    Value evaluate_call(const IrNode& node, Frame& frame) {
        auto values = arguments(node, 0, frame);
        if (node.poll) poll();
        return invoke(node.symbol, no_symbol, std::move(values), node.span, {}, &node);
    }

    Value evaluate_virtual_call(const IrNode& node, Frame& frame) {
        const auto receiver = evaluate(node.operands.at(0), frame);
        auto values = arguments(node, 1, frame);
        if (node.poll) poll();
        if (receiver.kind == Value::Kind::Reference) {
            // Dispatch on the runtime class, by name, as overrides match.
            const auto cls = object(receiver, node).cls;
            return invoke(implementation(cls, node.symbol, node), no_symbol, std::move(values), node.span, receiver);
        }
        if (receiver.kind != Value::Kind::Module) {
            unsupported(node, "method call on this receiver");
        }
        return invoke(dispatch(node.symbol, receiver.symbol), receiver.symbol, std::move(values), node.span, {}, &node);
    }

    Value evaluate_short_circuit(const IrNode& node, Frame& frame) {
        const bool left = condition(node.operands.at(0), frame);
        if (node.text == "&&" ? !left : left) {
            return bool_value(left);
        }
        return bool_value(condition(node.body.at(0), frame));
    }

    Value evaluate_load(const IrNode& node, Frame& frame) {
        // Only a local or parameter stands in the locals.
        if (const auto held = frame.locals.find(node.symbol); held != frame.locals.end()) return held->second;
        const auto kind = symbol(node.symbol).kind;
        if (kind == SymbolKind::Global) {
            if (limits_.constants && limits_.constants->contains(node.symbol)) {
                if (!globals_.contains(node.symbol)) {
                    auto value = evaluate(limits_.constants->at(node.symbol), frame);
                    globals_.emplace(node.symbol, std::move(value));
                }
                return globals_.at(node.symbol);
            }
            // A comptime requirement of an open module has its value only
            // in each provider (Comptime.md, Module requirements).
            if (limits_.cells && has_attribute(symbol(node.symbol), AttributeId::Comptime))
                throw Stop{Status::Unsupported, "'" + symbol(node.symbol).name +
                           "' is a comptime requirement, whose value each provider supplies", node.span, 0, 0,
                           node.symbol};
            if (limits_.cells)
                throw Stop{Status::Unsupported, "'" + symbol(node.symbol).name +
                           "' is a run-time binding", node.span, 0, 0, node.symbol};
            evaluate_global_qualifier(node, frame);
            const auto found = globals_.find(node.symbol);
            if (found == globals_.end()) {
                unsupported(node, "read of an uninitialized global");
            }
            return found->second;
        }
        const auto found = frame.locals.find(node.symbol);
        if (found == frame.locals.end() && deferred_binding(symbol(node.symbol))) {
            fault(node, "read of an uninitialized local");
        }
        if (found == frame.locals.end()) {
            if (limits_.cells)
                throw Stop{Status::Unsupported, "'" + symbol(node.symbol).name +
                           "' is a run-time binding", node.span, 0, 0, node.symbol};
            unsupported(node, "read of an unset local");
        }
        return found->second;
    }

    Value evaluate_other(const IrNode& node, Frame& frame) {
        switch (node.op) {
        case IrOp::Pending:
            if (!frame.result) unsupported(node, "pending outside a return");
            return *frame.result;
        case IrOp::String: {
            allocate(node, node.text.size());
            Value result;
            result.kind = Value::Kind::String;
            result.type = node.type;
            result.text = node.text;
            return result;
        }
        case IrOp::Reference: {
            const auto& target = symbol(node.symbol);
            if (target.kind == SymbolKind::Variant) {
                Value result;
                result.kind = Value::Kind::Variant;
                result.type = node.type;
                result.symbol = node.symbol;
                return result;
            }
            if (target.kind == SymbolKind::Module) {
                return module_value(node.symbol);
            }
            if (target.kind == SymbolKind::Import && target.type.kind == TypeKind::Module) {
                return module_value(target.type.symbol);
            }
            if (limits_.cells && (target.kind == SymbolKind::Function || target.kind == SymbolKind::Global))
                unsupported(node, "a function value is not available at compile time");
            unsupported(node, "reference to a non-value symbol");
        }
        case IrOp::Receiver:
            if (symbol(node.symbol).kind != SymbolKind::Module) {
                if (!frame.self) {
                    unsupported(node, "object receiver outside a method");
                }
                return *frame.self;
            }
            return module_value(frame.receiver != no_symbol ? frame.receiver : node.symbol);
        case IrOp::AnyPack:
            return evaluate(node.operands.at(0), frame);
        case IrOp::AnyTag: {
            const auto item = evaluate(node.operands.at(0), frame);
            const auto tag = any_tag(item.type);
            if (!tag) unsupported(node, "invalid dynamic value");
            return integer_value(node.type, false, *tag);
        }
        case IrOp::AnyUnpack: {
            auto item = evaluate(node.operands.at(0), frame);
            if (any_tag(item.type) != any_tag(node.type)) fault(node, "invalid dynamic value cast");
            item.type = node.type;
            return item;
        }
        case IrOp::TypeOf: {
            if (!limits_.type_info) unsupported(node, "typeof outside compilation");
            if (node.operands.empty()) return evaluate(limits_.type_info(node.type_arguments.at(0), node), frame);
            const auto value = evaluate(node.operands.front(), frame);
            auto actual = value.type;
            if (actual->kind == TypeKind::Object && value.handle != nil_handle) {
                const auto cls = object(value, node).cls;
                if (cls != actual->symbol) actual = symbol(cls).type;
            }
            return evaluate(limits_.type_info(actual, node), frame);
        }
        case IrOp::Reflect: {
            if (!limits_.cells || node.text != "object") unsupported(node, "reflection operation");
            allocate(node, 1 + node.body.size());
            HeapEntry snapshot{HeapEntry::Kind::Object, node.symbol, {}, {}, 0, false, 0};
            for (const auto& slot : node.body)
                snapshot.fields.emplace(slot.symbol, evaluate(slot.operands.at(0), frame));
            Value result;
            result.kind = Value::Kind::Reference;
            result.type = node.type;
            result.handle = heap_.entries.size();
            heap_.entries.push_back(std::move(snapshot));
            return result;
        }
        case IrOp::Allocate: {
            auto values = arguments(node, 0, frame);
            // The allocated class owns the constructor the node names; a
            // specialized closure is typed by its function signature but is
            // an instance of its own closure class.
            const auto cls = node.symbol != no_symbol && symbol(node.symbol).kind == SymbolKind::Function
                ? symbol(node.symbol).owner : node.type.symbol;
            allocate(node, 1 + values.size());
            heap_.entries.push_back({HeapEntry::Kind::Object, cls, {}, {}, 0, false, 0});
            Value result;
            result.kind = Value::Kind::Reference;
            result.type = node.type;
            result.handle = heap_.entries.size() - 1;
            prepare_reference_fields(cls, result);
            construct(cls, node.symbol, result, values, node.span);
            return result;
        }
        case IrOp::RepeatCollection:
        case IrOp::Collection: {
            auto values = arguments(node, 0, frame);
            allocate(node, 1);
            allocate(node, node.op == IrOp::RepeatCollection ? values.at(0).magnitude : values.size());
            if (node.op == IrOp::RepeatCollection) {
                const auto count = values[0].magnitude;
                if (count > limits_.budget || count > values.max_size())
                    throw Stop{Status::LimitReached, "collection allocation exceeds evaluation budget", node.span};
                const auto fill = std::move(values[1]);
                values.assign(static_cast<std::size_t>(count), fill);
            }
            const auto kind = node.type.kind == TypeKind::List ? HeapEntry::Kind::List : HeapEntry::Kind::Array;
            heap_.entries.push_back({kind, no_symbol, {}, std::move(values), 0, false, 0});
            Value result;
            result.kind = Value::Kind::Reference;
            result.type = node.type;
            result.handle = heap_.entries.size() - 1;
            return result;
        }
        case IrOp::CollectionVersion: {
            Value held;
            const auto& collection = read(node.operands.at(0), frame, held);
            return integer_value(node.type, false, collection_entry(collection, node).version);
        }
        case IrOp::Append: {
            allocate(node, 1);
            Value held;
            const auto& collection = read_before(node.operands.at(1), node.operands.at(0), frame, held);
            auto value = evaluate(node.operands.at(1), frame);
            auto& entry = collection_entry(collection, node);
            entry.elements.push_back(std::move(value));
            ++entry.version;
            return Value{};
        }
        case IrOp::RemoveAt: {
            Value held, held_index;
            const auto& collection = read_before(node.operands.at(1), node.operands.at(0), frame, held);
            const auto& index = read(node.operands.at(1), frame, held_index);
            auto& entry = collection_entry(collection, node);
            const auto position = element_index(entry, index, node);
            entry.elements.erase(entry.elements.begin() + static_cast<std::ptrdiff_t>(position));
            ++entry.version;
            return Value{};
        }
        case IrOp::BaseInitialize: {
            auto values = arguments(node, 1, frame);
            const auto self = evaluate(node.operands.at(0), frame);
            construct(symbol(owner_class(frame)).base, node.symbol, self, values, node.span);
            return Value{};
        }
        case IrOp::ComparisonChain:
            run_statement(node.body.at(0), frame);
            return evaluate(node.body.at(1), frame);
        case IrOp::Spawn:
            return spawn_task(node, frame, true);
        case IrOp::SchedulerCall: {
            if (node.text != "join" && node.text != "is_finished") {
                unsupported(node, "scheduler operation " + node.text);
            }
            const auto id = evaluate(node.operands.at(0), frame);
            auto& child = owned_task(id, node);
            if (node.text == "is_finished") {
                return bool_value(child.state == TaskState::Finished);
            }
            if (child.state != TaskState::Finished) {
                auto& me = task(current_);
                me.state = TaskState::Joining;
                me.waiting_for = child.id;
                suspend(me);
            }
            return child.result.value_or(Value{});
        }
        case IrOp::ExternalCall: {
            auto values = arguments(node, 0, frame);
            if (const auto kernel = kernel_binding(symbol(node.symbol))) {
                // A kernel call is not a host request (docs/runtime/Kernels.md):
                // it records no effect, and its result, its writes to the
                // arguments, and its trap are those of the runtime's kernel.
                return call_kernel(node, values, kernel->first, kernel->second);
            }
            if (limits_.cells) unsupported(node, "host or foreign call at compile time");
            effects_.push_back({qualified_name(program_, node.symbol), values});
            if (const auto& binding = symbol(node.symbol).host_binding;
                binding && binding->name == "neura.process.exit") {
                // The host ends the run; no task continues.
                Stop exit{Status::Exited, "process exit", node.span};
                exit.exit_status = values.at(0).magnitude;
                throw exit;
            }
            const auto& result = symbol(node.symbol).type;
            if (result.kind == TypeKind::Void) {
                return Value{};
            }
            // A host binding answers with its success variant. Only a
            // payload-free Ok can be modeled without a provider.
            const auto variants = host_variants(program_, result);
            if (!variants || !symbol(variants->success).payload_types.empty()) {
                unsupported(node, "external call with a result");
            }
            Value ok;
            ok.kind = Value::Kind::Variant;
            ok.type = result;
            ok.symbol = variants->success;
            return ok;
        }
        case IrOp::EnumConstruct: {
            Value result;
            result.kind = Value::Kind::Variant;
            result.type = node.type;
            result.symbol = node.symbol;
            result.payload = arguments(node, 0, frame);
            return result;
        }
        case IrOp::EnumTag: {
            Value held;
            const auto& value = read(node.operands.at(0), frame, held);
            if (value.kind != Value::Kind::Variant) {
                unsupported(node, "enum tag of a value that is not a variant");
            }
            return integer_value(node.type, false, variant_position(value.symbol));
        }
        case IrOp::EnumProject: {
            Value held;
            const auto& value = read(node.operands.at(0), frame, held);
            const auto index = static_cast<std::size_t>(std::stoul(node.text));
            if (value.kind != Value::Kind::Variant || index >= value.payload.size()) {
                unsupported(node, "projection of a missing variant field");
            }
            return value.payload[index];
        }
        case IrOp::ScopedValue: {
            for (std::size_t i = 0; i + 1 < node.body.size(); ++i) {
                if (const auto flow = run_statement(node.body[i], frame); flow != Flow::Next) throw ScopedExit{flow};
            }
            return evaluate(node.body.back(), frame);
        }
        case IrOp::SelectValue:
            return evaluate(condition(node.operands.at(0), frame) ? node.body.at(0) : node.alternative.at(0), frame);
        case IrOp::TrapMessage:
            trap(node, 3, evaluate(node.operands.at(0), frame).text);
        case IrOp::Nil: {
            Value result;
            result.kind = Value::Kind::Reference;
            result.type = node.type;
            result.handle = nil_handle;
            return result;
        }
        case IrOp::Tuple: {
            allocate(node, 1 + node.operands.size());
            auto values = arguments(node, 0, frame);
            heap_.entries.push_back({HeapEntry::Kind::Tuple, no_symbol, {}, std::move(values), 0, false, 0});
            Value result;
            result.kind = Value::Kind::Reference;
            result.type = node.type;
            result.handle = heap_.entries.size() - 1;
            return result;
        }
        case IrOp::Project: {
            Value held;
            const auto& tuple = read(node.operands.at(0), frame, held);
            const auto& item = entry(tuple, node);
            const auto index = static_cast<std::size_t>(std::stoul(node.text));
            if (item.kind != HeapEntry::Kind::Tuple || index >= item.elements.size()) {
                unsupported(node, "projection of a value that is not a tuple");
            }
            return item.elements[index];
        }
        case IrOp::TextSlice: {
            Value held;
            const auto& text = only_reads(node.operands.at(1))
                ? read_before(node.operands.at(2), node.operands.at(0), frame, held)
                : (held = evaluate(node.operands.at(0), frame));
            const auto start = evaluate(node.operands.at(1), frame);
            const auto end = evaluate(node.operands.at(2), frame);
            if (start.negative || end.negative) trap(node, 2, "negative index");
            const auto& bytes = text.text.str();
            if (start.magnitude > end.magnitude || end.magnitude > bytes.size()) fault(node, "text range out of bounds");
            const auto boundary = [&](U64 offset) {
                return offset == bytes.size() || (static_cast<unsigned char>(bytes[offset]) & 0xc0U) != 0x80U;
            };
            if (!boundary(start.magnitude) || !boundary(end.magnitude)) {
                fault(node, "text slice endpoints must be on UTF-8 boundaries");
            }
            allocate(node, end.magnitude - start.magnitude);
            Value result;
            result.kind = text.kind;
            result.type = text.type;
            result.text = bytes.substr(start.magnitude, end.magnitude - start.magnitude);
            return result;
        }
        case IrOp::ConcatText: {
            // Operands left to right, then the text of all of them.
            std::string bytes;
            Value result;
            for (std::size_t i = 0; i < node.operands.size(); ++i) {
                Value held;
                const auto& part = read(node.operands[i], frame, held);
                if (i == 0) {
                    result.kind = part.kind;
                    result.type = part.type;
                }
                allocate(node, part.text.size());
                bytes += part.text.str();
            }
            if (bytes.size() > 0x7fffffffU) fault(node, "text exceeds the int32 byte length limit");
            result.text = std::move(bytes);
            return result;
        }
        case IrOp::TextEqual: {
            Value held_left, held_right;
            const auto& left = read_before(node.operands.at(1), node.operands.at(0), frame, held_left);
            const auto& right = read(node.operands.at(1), frame, held_right);
            // The node's text is the source operator, == or !=.
            return bool_value((left.text == right.text) == (node.text != "!="));
        }
        case IrOp::TextFromUtf8: {
            const auto source = evaluate(node.operands.at(0), frame);
            const auto& item = collection_entry(source, node);
            std::string bytes;
            for (const auto& element : item.elements) bytes.push_back(static_cast<char>(element.magnitude));
            allocate(node, 1 + bytes.size());
            const bool valid = valid_utf8(bytes);
            Value text;
            text.kind = Value::Kind::String;
            text.type = node.type.arguments.at(1);
            text.text = valid ? bytes : std::string();
            heap_.entries.push_back({HeapEntry::Kind::Tuple, no_symbol, {}, {bool_value(valid), text}, 0, false, 0});
            Value result;
            result.kind = Value::Kind::Reference;
            result.type = node.type;
            result.handle = heap_.entries.size() - 1;
            return result;
        }
        case IrOp::ReinterpretFloat: {
            auto value = evaluate(node.operands.at(0), frame);
            value.kind = node.type.kind == TypeKind::Float ? Value::Kind::Float : Value::Kind::Integer;
            value.type = node.type;
            value.negative = false;
            return value;
        }
        case IrOp::ClassIs: {
            const auto value = evaluate(node.operands.at(0), frame);
            if (value.handle == nil_handle) return bool_value(false);
            return bool_value(instance_of(object(value, node).cls, node.type_arguments.at(0)));
        }
        case IrOp::ClassCast: {
            auto value = evaluate(node.operands.at(0), frame);
            if (value.handle != nil_handle && !instance_of(object(value, node).cls, node.type)) {
                fault(node, "invalid class cast");
            }
            value.type = node.type;
            return value;
        }
        case IrOp::ClassHash: {
            const auto value = evaluate(node.operands.at(0), frame);
            return integer_value(node.type, false, (identity(value, node) * U64{2654435761}) & 0xffffffffU);
        }
        case IrOp::ClassText: {
            const auto value = evaluate(node.operands.at(0), frame);
            const auto number = identity(value, node);
            Value result;
            result.kind = Value::Kind::String;
            result.type = node.type;
            result.text = qualified_class(object(value, node).cls) + "#" + std::to_string(number);
            return result;
        }
        case IrOp::ValueEquals: {
            const auto left = evaluate(node.operands.at(0), frame);
            const auto right = evaluate(node.operands.at(1), frame);
            return bool_value(value_equals(left, right, node.operands.at(0).type, node));
        }
        case IrOp::ValueHash: {
            const auto value = evaluate(node.operands.at(0), frame);
            return integer_value(node.type, false, value_hash(value, node.operands.at(0).type, node));
        }
        case IrOp::ValueText: {
            const auto value = evaluate(node.operands.at(0), frame);
            Value result;
            result.kind = Value::Kind::String;
            result.type = node.type;
            result.text = value_text(value, node.operands.at(0).type, node);
            allocate(node, result.text.size());
            return result;
        }
        case IrOp::Float: {
            const auto format = float_of(node.type, node);
            if (limits_.cells)
                return float_value(node.type, parse_float_literal(node.text, *float_format(node.type)).bits);
            // strtod and strtof round correctly; for the 16-bit formats the
            // double is rounded again.
            const auto text = node.text;
            if (format.width() == 32) {
                const float value = std::strtof(text.c_str(), nullptr);
                std::uint32_t bits = 0;
                std::memcpy(&bits, &value, 4);
                return float_value(node.type, bits);
            }
            return float_value(node.type, floats::encode(std::strtod(text.c_str(), nullptr), format));
        }
        default:
            if (limits_.cells)
                unsupported(node, "the operation '" + std::string(ir_op_spelling(node.op)) +
                                  "' is not available at compile time");
            unsupported(node, "the operation '" + std::string(ir_op_spelling(node.op)) +
                              "' is not supported by the reference evaluator");
        }
    }

    static floats::Format float_of(const IrType& type, const IrNode& node) {
        if (type.name == "float16") return {5, 10};
        if (type.name == "bfloat16") return {8, 7};
        if (type.name == "float32") return {8, 23};
        if (type.name == "float64") return {11, 52};
        unsupported(node, "float type " + type.name);
    }

    static Value float_value(const IrType& type, std::uint64_t bits) {
        Value result;
        result.kind = Value::Kind::Float;
        result.type = type;
        result.magnitude = bits;
        return result;
    }

    Value unary(const IrNode& node, const Value& operand) {
        if (node.text == "!" && operand.kind == Value::Kind::Bool) {
            return bool_value(!operand.boolean);
        }
        if (node.text == "-" && operand.kind == Value::Kind::Float) {
            const auto format = float_of(operand.type, node);
            return float_value(operand.type, operand.magnitude ^ (std::uint64_t{1} << (format.width() - 1)));
        }
        if (node.text == "~" && operand.kind == Value::Kind::Integer) {
            return word_value(node, ~word(operand));
        }
        if (node.text != "-" || operand.kind != Value::Kind::Integer) {
            unsupported(node, "unary operation");
        }
        return arithmetic_result(node, negated(exact(operand)));
    }

    Value word_value(const IrNode& node, U64 bits) {
        const ValueType type(node.type);
        if (type.bits() == 0) {
            unsupported(node, "bitwise operation on " + node.type.name);
        }
        const auto mask = word_mask(type.bits());
        bits &= mask;
        const bool negative = type.is_signed() && ((bits >> (type.bits() - 1)) != 0);
        return integer_value(type, negative, negative ? ((~bits + 1) & mask) : bits);
    }

    Value arithmetic_result(const IrNode& node, const Exact& result) {
        const ValueType type(node.type);
        if (type.bits() == 0) {
            unsupported(node, "arithmetic on " + node.type.name);
        }
        if (!fits(result, {type.bits(), type.is_signed()})) {
            trap(node, 1, "overflow");
        }
        return integer_value(type, result.negative, result.magnitude);
    }

    Value convert(const IrNode& node, const Value& operand) {
        if (node.type.kind == TypeKind::Float) {
            const auto to = float_of(node.type, node);
            if (operand.kind == Value::Kind::Float) {
                return float_value(node.type, floats::convert(operand.magnitude, float_of(operand.type, node), to));
            }
            // The conversion to double rounds correctly; a second rounding
            // to a narrower format is innocuous (float_reference.hpp).
            const double magnitude = static_cast<double>(operand.magnitude);
            return float_value(node.type, floats::encode(operand.negative ? -magnitude : magnitude, to));
        }
        if (operand.kind == Value::Kind::Float) {
            const double value = floats::decode(operand.magnitude, float_of(operand.type, node));
            if (std::isnan(value) || std::isinf(value)) {
                trap(node, 1, "conversion of a NaN or an infinity");
            }
            const double truncated = std::trunc(value);
            if (std::fabs(truncated) >= 18446744073709551616.0) {
                trap(node, 1, "conversion out of range");
            }
            const Exact exact_value{truncated < 0, static_cast<U64>(std::fabs(truncated)), false};
            const auto format = format_of(node.type);
            if (!format) {
                unsupported(node, "conversion to " + node.type.name);
            }
            if (!fits(normalized(exact_value), *format)) {
                trap(node, 1, "conversion out of range");
            }
            return integer_value(node.type, exact_value.negative && exact_value.magnitude != 0, exact_value.magnitude);
        }
        Exact value;
        if (operand.kind == Value::Kind::Integer) {
            value = exact(operand);
        } else if (operand.kind == Value::Kind::Variant) {
            value.magnitude = variant_position(operand.symbol);
        } else {
            unsupported(node, "conversion of this operand");
        }
        const ValueType type(node.type);
        if (type.bits() == 0) {
            unsupported(node, "conversion to " + node.type.name);
        }
        if (!fits(value, {type.bits(), type.is_signed()}) || (node.type.kind == TypeKind::Char &&
            (value.magnitude > 0x10ffff || (value.magnitude >= 0xd800 && value.magnitude <= 0xdfff)))) {
            trap(node, 1, "conversion out of range");
        }
        return integer_value(type, value.negative, value.magnitude);
    }

    // The reference is into heap_.entries, a vector: any allocation, and so
    // any evaluated call or method, can move the entries and invalidate it.
    // Take it only after every operand is evaluated, and read the entry again
    // after calling back into the evaluator.
    HeapEntry& entry(const Value& value, const IrNode& node) {
        if (value.kind == Value::Kind::Reference && value.handle == nil_handle) {
            fault(node, "nil class reference");
        }
        if (value.kind != Value::Kind::Reference || value.handle >= heap_.entries.size()) {
            unsupported(node, "a reference operand that is not a reference");
        }
        auto& item = heap_.entries[value.handle];
        if (item.freed) {
            fault(node, "use of a destroyed object");
        }
        return item;
    }

    HeapEntry& object(const Value& value, const IrNode& node) {
        auto& item = entry(value, node);
        if (item.kind != HeapEntry::Kind::Object) {
            unsupported(node, "an object operand that is a collection");
        }
        return item;
    }

    HeapEntry& collection_entry(const Value& value, const IrNode& node) {
        auto& item = entry(value, node);
        if (item.kind == HeapEntry::Kind::Object) {
            unsupported(node, "a collection operand that is an object");
        }
        return item;
    }

    // A negative index is a program trap; one at or past the length is a
    // runtime bounds fault.
    std::size_t element_index(const HeapEntry& item, const Value& index, const IrNode& node) {
        if (index.kind != Value::Kind::Integer) {
            unsupported(node, "a non-integer index");
        }
        if (index.negative) {
            trap(node, 2, "negative index");
        }
        if (index.magnitude >= item.elements.size()) {
            fault(node, bounds_failure(index.magnitude, item.elements.size()));
        }
        return static_cast<std::size_t>(index.magnitude);
    }

    SymbolId own_member(SymbolId owner, std::string_view name) const {
        const auto key = std::make_pair(owner, std::string(name));
        if (const auto found = members_.find(key); found != members_.end()) return found->second;
        SymbolId result = no_symbol;
        for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
            const auto& item = symbol(id);
            if (item.owner == owner && item.name == name &&
                (item.kind == SymbolKind::Function || item.kind == SymbolKind::Field)) {
                result = id;
                break;
            }
        }
        members_.emplace(key, result);
        return result;
    }

    // The method with `method`'s name that the runtime class or its nearest
    // base defines with a body, among those the call may run
    // (neura-ir/dispatch.hpp): a private method runs itself.
    SymbolId implementation(SymbolId cls, SymbolId method, const IrNode& node) const {
        for (auto scope = cls; scope != no_symbol; scope = symbol(scope).base) {
            const auto found = own_member(scope, symbol(method).name);
            if (found != no_symbol && symbol(found).kind == SymbolKind::Function && symbol(found).has_body &&
                may_select(program_, method, found)) {
                return found;
            }
        }
        // An interface default body, the most specific first: the class and
        // its bases come before the interfaces they implement.
        for (const auto& view : nominal_views(program_, symbol(cls).type)) {
            if (view.symbol >= program_.symbols.size() || symbol(view.symbol).kind != SymbolKind::Interface) continue;
            const auto found = own_member(view.symbol, symbol(method).name);
            if (found != no_symbol && symbol(found).kind == SymbolKind::Function && symbol(found).has_body &&
                may_select(program_, method, found)) {
                return found;
            }
        }
        unsupported(node, "no implementation of " + symbol(method).name + " in " + symbol(cls).name);
    }

    // ---- Kernel calls (docs/runtime/Kernels.md, "Running a kernel") ----
    //
    // The kernel itself is the runtime's: the call goes through the thunk of
    // the generated table (kernel_table.inc), as NVM's does. The evaluator
    // only moves values in and out: it views or packs the arguments, sizes
    // the outputs by their buffer formulas, runs the kernel, copies writable
    // arguments back when the kernel succeeds, and builds the result.
    // Compile-time runs also charge the declared kernel steps.

    // The bits of a scalar argument or element as the C scalar of `kind`
    // holds them: two's complement for an integer, the encoding of a float.
    static U64 scalar_bits(const Value& value, kernels::Kind kind, const IrNode& node) {
        if (kind == kernels::Kind::Bool) {
            if (value.kind != Value::Kind::Bool) unsupported(node, "a kernel bool argument that is not a bool");
            return value.boolean ? 1 : 0;
        }
        if (kernels::float_kind(kind)) {
            if (value.kind != Value::Kind::Float) unsupported(node, "a kernel float argument that is not a float");
            return value.magnitude;
        }
        if (value.kind != Value::Kind::Integer) unsupported(node, "a kernel integer argument that is not an integer");
        return word(value) & word_mask(kernels::scalar_width(kind));
    }

    // The value a formula sees for a scalar argument: a negative or NaN value
    // counts as 0 (neura_kernel.h, "Formulas").
    static U64 formula_scalar(const Value& value, kernels::Kind kind) {
        if (kernels::float_kind(kind)) {
            double number = 0;
            if (kind == kernels::Kind::F32) {
                float single = 0;
                const auto low = static_cast<std::uint32_t>(value.magnitude);
                std::memcpy(&single, &low, sizeof single);
                number = single;
            } else {
                std::memcpy(&number, &value.magnitude, sizeof number);
            }
            if (!(number > 0)) return 0;
            return number >= 18446744073709551615.0 ? std::numeric_limits<U64>::max() : static_cast<U64>(number);
        }
        if (kind == kernels::Kind::Bool) return value.boolean ? 1 : 0;
        return value.negative ? 0 : value.magnitude;
    }

    static void store_scalar(kernels::Kind kind, U64 bits, unsigned char* out) {
        const auto width = kernels::scalar_width(kind) / 8;
        for (unsigned i = 0; i < width; ++i) out[i] = static_cast<unsigned char>(bits >> (8 * i));
    }

    static U64 load_scalar(kernels::Kind kind, const unsigned char* in) {
        const auto width = kernels::scalar_width(kind) / 8;
        U64 bits = 0;
        for (unsigned i = 0; i < width; ++i) bits |= static_cast<U64>(in[i]) << (8 * i);
        if (kind == kernels::Kind::Bool) return bits != 0;
        return bits;
    }

    // The Value of the C scalar `bits` of `kind`, with Neura type `type`.
    static Value scalar_value(kernels::Kind kind, U64 bits, const IrType& type) {
        if (kind == kernels::Kind::Bool) {
            auto result = bool_value(bits != 0);
            result.type = type;
            return result;
        }
        if (kernels::float_kind(kind)) return float_value(type, bits);
        const auto width = kernels::scalar_width(kind);
        bits &= word_mask(width);
        if (kernels::signed_kind(kind) && ((bits >> (width - 1)) & 1U) != 0) {
            return integer_value(type, true, (U64{0} - bits) & word_mask(width));
        }
        return integer_value(type, false, bits);
    }

    Value reference_to(std::size_t handle, const IrType& type) {
        Value result;
        result.kind = Value::Kind::Reference;
        result.type = type;
        result.handle = handle;
        return result;
    }

    // A new List<uint8> of `bytes`, of type `type`.
    Value byte_list(std::span<const unsigned char> bytes, const IrType& type, const IrNode& node) {
        if (type.kind != TypeKind::List || type.arguments.size() != 1) {
            unsupported(node, "a kernel bytes result that is not a list");
        }
        allocate(node, 1);
        allocate(node, bytes.size());
        std::vector<Value> elements;
        elements.reserve(bytes.size());
        for (const auto byte : bytes) elements.push_back(integer_value(type.arguments[0], false, byte));
        heap_.entries.push_back({HeapEntry::Kind::List, no_symbol, {}, std::move(elements), 0, false, 0});
        return reference_to(heap_.entries.size() - 1, type);
    }

    // As many C parameters as NVM supports (src/nvm/machine.cpp).
    static constexpr std::size_t max_kernel_params = 16;

    Value call_kernel(const IrNode& node, const std::vector<Value>& values, const std::string& name,
                      std::uint32_t version) {
        using kernels::Kind;
        using kernels::Role;
        const auto* info = kernels::find_kernel(name, version);
        if (!info) unsupported(node, "kernel " + name + " is not in the kernel table");
        const auto binding = kernels::plan_binding(*info);
        if (binding.problem || info->param_count > max_kernel_params) {
            unsupported(node, "kernel " + name + " has no binding");
        }
        if (values.size() != binding.arguments.size()) unsupported(node, "kernel " + name + " argument count");
        const auto count = info->param_count;

        // Copy every argument out of the heap first: nothing below holds a
        // reference into heap_.entries across an allocation.
        std::vector<std::vector<unsigned char>> buffers(count);
        std::vector<U64> formula(count, 0);
        std::vector<U64> scalars(count, 0);
        for (std::size_t a = 0; a < binding.arguments.size(); ++a) {
            const auto p = binding.arguments[a];
            const auto kind = info->params[p];
            const auto& value = values[a];
            if (kernels::scalar_kind(kind)) {
                scalars[p] = scalar_bits(value, kind, node);
                formula[p] = formula_scalar(value, kind);
                continue;
            }
            auto& buffer = buffers[p];
            if (kind == Kind::Text) {
                if (value.kind != Value::Kind::String) unsupported(node, "a kernel text argument that is not a string");
                buffer.assign(value.text.str().begin(), value.text.str().end());
                formula[p] = buffer.size();
                continue;
            }
            const auto element = kernels::element_kind(kind);
            const auto width = kernels::scalar_width(element) / 8;
            const auto& item = collection_entry(value, node);
            buffer.resize(item.elements.size() * width);
            for (std::size_t i = 0; i < item.elements.size(); ++i) {
                store_scalar(element, scalar_bits(item.elements[i], element, node), &buffer[i * width]);
            }
            formula[p] = item.elements.size();
        }

        if (limits_.cells) {
            const auto cost = kernels::evaluate(info->cost, formula.data());
            if (cost > limits_.budget - spent_)
                throw Stop{Status::LimitReached, "compile-time kernel step budget exhausted", node.span};
            spent_ += cost;
        }
        std::vector<U64> sizes(count, 0);
        for (std::size_t i = 0; i < info->buffer_count; ++i) {
            sizes[info->buffers[i].param] = kernels::evaluate(info->buffers[i].size, formula.data());
            allocate(node, sizes[info->buffers[i].param]);
        }

        // Lay out the C arguments: args[p] points to the p-th C argument.
        struct View {
            const void* data;
            U64 len;
        };
        std::array<View, max_kernel_params> views{};
        std::array<neura_state, max_kernel_params> states{};
        std::array<neura_state*, max_kernel_params> state_pointers{};
        std::array<neura_out_bytes, max_kernel_params> outputs{};
        std::array<neura_out_bytes*, max_kernel_params> output_pointers{};
        std::array<U64, max_kernel_params> results{};
        std::array<void*, max_kernel_params> result_pointers{};
        std::array<unsigned char, max_kernel_params * 8> scalar_cells{};
        std::array<void*, max_kernel_params> pointers{};
        for (std::size_t p = 0; p < count; ++p) {
            const auto kind = info->params[p];
            switch (binding.roles[p]) {
            case Role::Argument:
                if (kernels::scalar_kind(kind)) {
                    store_scalar(kind, scalars[p], &scalar_cells[p * 8]);
                    pointers[p] = &scalar_cells[p * 8];
                } else if (kind == Kind::State) {
                    states[p] = {buffers[p].data(), buffers[p].size()};
                    state_pointers[p] = &states[p];
                    pointers[p] = &state_pointers[p];
                } else {
                    // A text view counts bytes; element_kind leaves Text as is.
                    const auto width =
                        kind == Kind::Text ? 1 : kernels::scalar_width(kernels::element_kind(kind)) / 8;
                    views[p] = {buffers[p].data(), buffers[p].size() / width};
                    pointers[p] = &views[p];
                }
                break;
            case Role::Scratch: {
                const auto width = kernels::scalar_width(kernels::element_kind(kind)) / 8;
                buffers[p].assign(static_cast<std::size_t>(sizes[p]) * width, 0);
                views[p] = {buffers[p].data(), sizes[p]};
                pointers[p] = &views[p];
                break;
            }
            case Role::Output:
            case Role::ErrorOffset:
                if (kind == Kind::OutText || kind == Kind::OutBytes) {
                    buffers[p].assign(static_cast<std::size_t>(sizes[p]), 0);
                    outputs[p] = {buffers[p].data(), 0, sizes[p]};
                    output_pointers[p] = &outputs[p];
                    pointers[p] = &output_pointers[p];
                } else {
                    result_pointers[p] = &results[p];
                    pointers[p] = &result_pointers[p];
                }
                break;
            }
        }

        // Run it; an output found too small is grown once, as NVM does.
        alignas(8) unsigned char returned[8]{};
        neura_status status = NEURA_OK;
        for (int attempt = 0;; ++attempt) {
            info->thunk(pointers.data(), returned);
            if (info->result != Kind::Status) break;
            std::memcpy(&status, returned, sizeof status);
            if (status != NEURA_NEED_CAPACITY || attempt == 1 || binding.value_param == kernels::Binding::none) break;
            auto& out = outputs[binding.value_param];
            if (out.len <= out.cap) break;
            auto& buffer = buffers[binding.value_param];
            if (out.len > buffer.max_size())
                throw Stop{Status::LimitReached, "kernel output exceeds evaluation capacity", node.span};
            // Capacity can grow past the declared initial buffer size. Charge
            // that growth before performing a host allocation.
            allocate(node, out.len - out.cap);
            buffer.assign(static_cast<std::size_t>(out.len), 0);
            out = {buffer.data(), 0, buffer.size()};
        }
        const bool error = status >= NEURA_ERR_INVALID_START_BYTE && status < NEURA_TRAP_OFFSET_OUT_OF_RANGE;
        if (status != NEURA_OK && !(error && binding.result == kernels::ResultShape::Outcome)) {
            // The program trap of the Neura code the kernel replaces.
            trap(node, 3, neura_kernel_status_message(status));
        }

        // Copy writable arguments back, element by element, keeping each
        // element's type. Nothing has been allocated since the copy in.
        for (std::size_t a = 0; a < binding.arguments.size(); ++a) {
            const auto p = binding.arguments[a];
            const auto kind = info->params[p];
            if (kind != Kind::State && !kernels::mut_kind(kind)) continue;
            const auto element = kernels::element_kind(kind);
            const auto width = kernels::scalar_width(element) / 8;
            auto& item = collection_entry(values[a], node);
            for (std::size_t i = 0; i < item.elements.size() && (i + 1) * width <= buffers[p].size(); ++i) {
                auto& slot = item.elements[i];
                slot = scalar_value(element, load_scalar(element, &buffers[p][i * width]), slot.type);
            }
        }

        // The result. Text and byte outputs are copied out of the buffers
        // before anything is allocated.
        const auto& result_type = symbol(node.symbol).type;
        const auto make_value = [&](const IrType& type, bool empty) -> Value {
            const auto kind = binding.value_kind;
            if (kind == Kind::OutText || kind == Kind::OutBytes) {
                const auto& out = outputs[binding.value_param];
                const auto length = empty ? 0 : static_cast<std::size_t>(std::min(out.len, out.cap));
                const auto bytes = std::span<const unsigned char>(buffers[binding.value_param]).first(length);
                if (kind == Kind::OutBytes) return byte_list(bytes, type, node);
                Value text;
                text.kind = Value::Kind::String;
                text.type = type;
                text.text = std::string(bytes.begin(), bytes.end());
                if (!valid_utf8(text.text)) fault(node, "invalid text");
                return text;
            }
            U64 bits = 0;
            if (!empty) {
                if (binding.value_param == kernels::Binding::none) {
                    bits = load_scalar(kind, returned);
                } else {
                    unsigned char cell[8];
                    std::memcpy(cell, &results[binding.value_param], sizeof cell);
                    bits = load_scalar(kind, cell);
                }
            }
            return scalar_value(kind, bits, type);
        };
        switch (binding.result) {
        case kernels::ResultShape::Void:
            return Value{};
        case kernels::ResultShape::Scalar:
        case kernels::ResultShape::Text:
        case kernels::ResultShape::Bytes:
            return make_value(result_type, false);
        case kernels::ResultShape::Outcome: {
            if (result_type.kind != TypeKind::Tuple || result_type.arguments.size() < 2) {
                unsupported(node, "a kernel outcome that is not a tuple");
            }
            std::vector<Value> fields;
            fields.push_back(integer_value(result_type.arguments[0], false, static_cast<U64>(status)));
            U64 offset = 0;
            if (error) {
                unsigned char cell[8];
                std::memcpy(cell, &results[binding.error_param], sizeof cell);
                offset = load_scalar(Kind::I64, cell);
            }
            fields.push_back(scalar_value(Kind::I64, offset, result_type.arguments[1]));
            if (result_type.arguments.size() == 3) fields.push_back(make_value(result_type.arguments[2], error));
            allocate(node, 1 + fields.size());
            heap_.entries.push_back({HeapEntry::Kind::Tuple, no_symbol, {}, std::move(fields), 0, false, 0});
            return reference_to(heap_.entries.size() - 1, result_type);
        }
        }
        return Value{};
    }

    static bool valid_utf8(const std::string& bytes) {
        std::size_t i = 0;
        while (i < bytes.size()) {
            const auto b0 = static_cast<unsigned char>(bytes[i]);
            std::size_t length = 0;
            std::uint32_t scalar = 0;
            if (b0 < 0x80U) { ++i; continue; }
            if ((b0 & 0xe0U) == 0xc0U) { length = 2; scalar = b0 & 0x1fU; }
            else if ((b0 & 0xf0U) == 0xe0U) { length = 3; scalar = b0 & 0x0fU; }
            else if ((b0 & 0xf8U) == 0xf0U) { length = 4; scalar = b0 & 0x07U; }
            else return false;
            if (i + length > bytes.size()) return false;
            for (std::size_t k = 1; k < length; ++k) {
                const auto b = static_cast<unsigned char>(bytes[i + k]);
                if ((b & 0xc0U) != 0x80U) return false;
                scalar = (scalar << 6) | (b & 0x3fU);
            }
            const std::uint32_t minimum = length == 2 ? 0x80U : length == 3 ? 0x800U : 0x10000U;
            if (scalar < minimum || scalar > 0x10ffffU || (scalar >= 0xd800U && scalar <= 0xdfffU)) return false;
            i += length;
        }
        return true;
    }

    // Whether an object of runtime class `cls` is an instance of `target`.
    bool instance_of(SymbolId cls, const IrType& target) const {
        if (target.kind == TypeKind::Object && target.symbol == root_class()) return true;
        return nominal_assignable(program_, symbol(cls).type, target);
    }

    SymbolId root_class() const {
        for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
            if (symbol(id).kind == SymbolKind::Class && symbol(id).name == "$class") return id;
        }
        return no_symbol;
    }

    // The class name qualified by its modules, without the file.
    std::string qualified_class(SymbolId cls) const {
        std::string name = symbol(cls).name;
        for (auto owner = symbol(cls).owner; owner != no_symbol && symbol(owner).kind != SymbolKind::File;
             owner = symbol(owner).owner) {
            name = symbol(owner).name + "." + name;
        }
        return name;
    }

    U64 identity(const Value& value, const IrNode& node) {
        auto& item = object(value, node);
        if (item.identity == 0) item.identity = ++identities_;
        return item.identity;
    }

    // Calls the root class member `name` (equals, hash_code, or to_string) on
    // a live object, with dynamic dispatch.
    Value class_member(const Value& receiver, std::string_view name, std::vector<Value> arguments,
                       const IrNode& node) {
        const auto method = own_member(root_class(), name);
        if (method == no_symbol) unsupported(node, "no root class member " + std::string(name));
        const auto cls = object(receiver, node).cls;
        return invoke(implementation(cls, method, node), no_symbol, arguments, node.span, receiver);
    }

    static bool class_type(const IrType& type) {
        return type.kind == TypeKind::Object;
    }

    // Value member contracts (Stdlib.md section 5.2), written from the
    // specification rather than from the converter's circuits.
    bool value_equals(const Value& a, const Value& b, const IrType& type, const IrNode& node) {
        switch (type.kind) {
        case TypeKind::Bool: return a.boolean == b.boolean;
        case TypeKind::Char:
        case TypeKind::Integer: return a.negative == b.negative && a.magnitude == b.magnitude;
        case TypeKind::Float: {
            const auto format = float_of(type, node);
            if (node.text == "==")
                return floats::compare(floats::Compare::Equal, a.magnitude, b.magnitude, format);
            return a.magnitude == b.magnitude || (floats::is_nan(a.magnitude, format) && floats::is_nan(b.magnitude, format));
        }
        case TypeKind::String: return a.text == b.text;
        case TypeKind::Enum:
            if (a.symbol != b.symbol || a.payload.size() != b.payload.size()) return false;
            for (std::size_t i = 0; i < a.payload.size(); ++i) {
                if (limits_.cells) spend(node.span);
                if (!value_equals(a.payload[i], b.payload[i], a.payload[i].type, node)) return false;
            }
            return true;
        case TypeKind::Record: {
            const auto fields = record_fields(program_, type.symbol);
            const auto components = record_component_types(program_, type);
            for (std::size_t i = 0; i < fields.size(); ++i) {
                if (limits_.cells) spend(node.span);
                const auto left = object(a, node).fields.at(fields[i]);
                const auto right = object(b, node).fields.at(fields[i]);
                if (!value_equals(left, right, components[i], node)) return false;
            }
            return true;
        }
        case TypeKind::Tuple:
        case TypeKind::Array:
        case TypeKind::List: {
            // An element's equals method can allocate, which moves the heap's
            // entries, and can change either collection. Each element is
            // therefore read again from the heap and compared as a copy.
            if (entry(a, node).elements.size() != entry(b, node).elements.size()) return false;
            for (std::size_t i = 0; i < entry(a, node).elements.size() && i < entry(b, node).elements.size(); ++i) {
                if (limits_.cells) spend(node.span);
                const auto& element = type.kind == TypeKind::Tuple ? type.arguments.at(i) : type.arguments.at(0);
                const Value left = entry(a, node).elements[i];
                const Value right = entry(b, node).elements[i];
                if (!value_equals(left, right, element, node)) return false;
            }
            return true;
        }
        case TypeKind::Object: {
            if (a.handle == nil_handle || b.handle == nil_handle) return a.handle == b.handle;
            auto other = b;
            other.type = IrType{TypeKind::Object, "$class", root_class(), {}};
            return class_member(a, "equals", {other}, node).boolean;
        }
        default:
            unsupported(node, "value equality of " + type.name);
        }
    }

    U64 value_hash(const Value& value, const IrType& type, const IrNode& node) {
        constexpr U64 low = 0xffffffffU;
        switch (type.kind) {
        case TypeKind::Bool: return value.boolean ? 1231 : 1237;
        case TypeKind::Integer: {
            const auto pattern = value.negative ? (~value.magnitude + 1) : value.magnitude;
            const auto format = format_of(type);
            if (format && format->bits == 64) return (pattern & low) ^ (pattern >> 32);
            return pattern & low;
        }
        case TypeKind::Float: {
            const auto format = float_of(type, node);
            auto bits = value.magnitude;
            const auto width = 1 + format.exponent_bits + format.fraction_bits;
            if (floats::is_nan(bits, format)) {
                bits = (((U64{1} << format.exponent_bits) - 1) << format.fraction_bits) |
                       (U64{1} << (format.fraction_bits - 1));
            }
            if (width == 64) return (bits & low) ^ (bits >> 32);
            return bits & low;
        }
        case TypeKind::String: {
            U64 hash = 0;
            for (const auto byte : value.text.str()) hash = (hash * 31 + static_cast<unsigned char>(byte)) & low;
            return hash;
        }
        case TypeKind::Enum:
            if (value.kind != Value::Kind::Variant || !value.payload.empty())
                unsupported(node, "value hash of an enum with payloads");
            return variant_position(value.symbol);
        case TypeKind::Tuple:
        case TypeKind::Array:
        case TypeKind::List: {
            U64 hash = 1;
            // As in value_equals: hash_code can allocate or change the
            // collection, so no reference into the heap is kept across it.
            for (std::size_t i = 0; i < entry(value, node).elements.size(); ++i) {
                const auto& element = type.kind == TypeKind::Tuple ? type.arguments.at(i) : type.arguments.at(0);
                const Value item = entry(value, node).elements[i];
                hash = (hash * 31 + value_hash(item, element, node)) & low;
            }
            return hash;
        }
        case TypeKind::Object:
            if (value.handle == nil_handle) return 0;
            return class_member(value, "hash_code", {}, node).magnitude;
        default:
            unsupported(node, "value hash of " + type.name);
        }
    }

    std::string value_text(const Value& value, const IrType& type, const IrNode& node) {
        switch (type.kind) {
        case TypeKind::Bool: return value.boolean ? "true" : "false";
        case TypeKind::Integer: return (value.negative ? "-" : "") + std::to_string(value.magnitude);
        case TypeKind::Float: return float_text(value.magnitude, float_of(type, node));
        case TypeKind::String: return value.text;
        case TypeKind::Char: return utf8_text(value.magnitude);
        case TypeKind::Enum: {
            // As the backend's aggregate to_string writes it
            // (compile_value_member): an optional as nil, its payload's
            // text, or Some(...) around a payload absent at its innermost
            // layer; another variant as `Name`, `Name(a, b)` or
            // `Name{x: a, y: b}`.
            if (value.kind == Value::Kind::Reference && value.handle == nil_handle) return "nil";
            if (value.kind != Value::Kind::Variant) unsupported(node, "the text of an enum value that is not a variant");
            std::optional<IrType> optional;
            if (is_library_optional(program_, type.symbol) && type.arguments.size() == 1) optional = type.arguments[0];
            else optional = library_optional_payload(program_, type.symbol);
            if (optional) {
                if (value.payload.empty()) return "nil";
                const auto& inner = value.payload.front();
                const auto text = value_text(inner, *optional, node);
                return absent_innermost(inner, *optional) ? "Some(" + text + ")" : text;
            }
            const auto& variant = symbol(value.symbol);
            if (value.payload.empty()) return variant.name;
            const bool named = !variant.payload_names.empty();
            std::string text = variant.name + (named ? "{" : "(");
            for (std::size_t i = 0; i < value.payload.size(); ++i) {
                if (i) text += ", ";
                if (named && i < variant.payload_names.size()) text += variant.payload_names[i] + ": ";
                text += value_text(value.payload[i], value.payload[i].type, node);
            }
            return text + (named ? "}" : ")");
        }
        case TypeKind::Record: {
            // `Name(x: 1, y: 2)`, with the record's qualified name.
            const auto fields = record_fields(program_, type.symbol);
            const auto components = record_component_types(program_, type);
            std::string text = record_qualified_name(program_, type.symbol) + "(";
            for (std::size_t i = 0; i < fields.size(); ++i) {
                const Value component = object(value, node).fields.at(fields[i]);
                text += (i ? ", " : "") + symbol(fields[i]).name + ": " + value_text(component, components[i], node);
            }
            return text + ")";
        }
        case TypeKind::Tuple:
        case TypeKind::Array:
        case TypeKind::List: {
            // A tuple as the source spells it: `(1, a)`, and `(7,)` for one
            // element; an array or a list in brackets.
            const bool tuple = type.kind == TypeKind::Tuple;
            std::string text = tuple ? "(" : "[";
            // As in value_equals: to_string can allocate or change the
            // collection, so no reference into the heap is kept across it.
            for (std::size_t i = 0; i < entry(value, node).elements.size(); ++i) {
                const auto& element = type.kind == TypeKind::Tuple ? type.arguments.at(i) : type.arguments.at(0);
                const Value item = entry(value, node).elements[i];
                text += (i == 0 ? "" : ", ") + value_text(item, element, node);
            }
            if (!tuple) return text + "]";
            return text + (type.arguments.size() == 1 ? ",)" : ")");
        }
        case TypeKind::Object:
            if (value.handle == nil_handle) return "nil";
            return class_member(value, "to_string", {}, node).text;
        default:
            unsupported(node, "the text of a value of type " + type.name);
        }
    }

    // Whether an optional's payload is absent at its innermost layer.
    bool absent_innermost(const Value& value, const IrType& type) const {
        if (value.kind == Value::Kind::Reference && value.handle == nil_handle) return true;
        if (type.kind != TypeKind::Enum || value.kind != Value::Kind::Variant) return false;
        std::optional<IrType> inner;
        if (is_library_optional(program_, type.symbol) && type.arguments.size() == 1) inner = type.arguments[0];
        else inner = library_optional_payload(program_, type.symbol);
        if (!inner) return false;
        if (value.payload.empty()) return true;
        return absent_innermost(value.payload.front(), *inner);
    }

    static std::string utf8_text(U64 code) {
        std::string text;
        if (code < 0x80) {
            text += static_cast<char>(code);
        } else if (code < 0x800) {
            text += static_cast<char>(0xc0 | (code >> 6));
            text += static_cast<char>(0x80 | (code & 0x3f));
        } else if (code < 0x10000) {
            text += static_cast<char>(0xe0 | (code >> 12));
            text += static_cast<char>(0x80 | ((code >> 6) & 0x3f));
            text += static_cast<char>(0x80 | (code & 0x3f));
        } else {
            text += static_cast<char>(0xf0 | (code >> 18));
            text += static_cast<char>(0x80 | ((code >> 12) & 0x3f));
            text += static_cast<char>(0x80 | ((code >> 6) & 0x3f));
            text += static_cast<char>(0x80 | (code & 0x3f));
        }
        return text;
    }

    // Shortest decimal text that reads back as the same value (Stdlib.md
    // section 7.5), from the C++ library's shortest round-trip conversion
    // for binary32 and binary64 and a search over printf precisions for the
    // 16-bit formats.
    static std::string float_text(U64 bits, floats::Format format) {
        const auto width = 1 + format.exponent_bits + format.fraction_bits;
        const bool negative = ((bits >> (width - 1)) & 1U) != 0;
        const auto magnitude = bits & ((U64{1} << (width - 1)) - 1);
        const std::string sign = negative ? "-" : "";
        if (floats::is_nan(bits, format)) return "NaN";
        const auto infinity = ((U64{1} << format.exponent_bits) - 1) << format.fraction_bits;
        if (magnitude == infinity) return sign + "Infinity";
        if (magnitude == 0) return sign + "0.0";
        char buffer[64];
        std::string scientific;
        if (width == 64) {
            double value = 0;
            std::memcpy(&value, &magnitude, sizeof value);
            const auto end = std::to_chars(buffer, buffer + sizeof buffer, value, std::chars_format::scientific).ptr;
            scientific.assign(buffer, end);
        } else if (width == 32 && format.fraction_bits == 23) {
            const auto narrow = static_cast<std::uint32_t>(magnitude);
            float value = 0;
            std::memcpy(&value, &narrow, sizeof value);
            const auto end = std::to_chars(buffer, buffer + sizeof buffer, value, std::chars_format::scientific).ptr;
            scientific.assign(buffer, end);
        } else {
            // For each digit count, the correctly rounded decimal and its two
            // neighbors are the candidates; the shortest that reads back
            // wins, the closest of those, then the one with an even last
            // digit.
            const double value = floats::decode(magnitude, format);
            for (int precision = 0; precision < 17 && scientific.empty(); ++precision) {
                std::snprintf(buffer, sizeof buffer, "%.*e", precision, value);
                const std::string rounded = buffer;
                const auto mark = rounded.find('e');
                std::string mantissa = rounded.substr(0, mark);
                mantissa.erase(std::remove(mantissa.begin(), mantissa.end(), '.'), mantissa.end());
                const auto exponent = std::stoi(rounded.substr(mark + 1)) - precision;
                const auto center = std::stoull(mantissa);
                long double best_distance = -1;
                std::uint64_t best = 0;
                for (const auto candidate : {center - 1, center, center + 1}) {
                    if (candidate == 0 || (candidate == center - 1 && center == 0)) continue;
                    std::snprintf(buffer, sizeof buffer, "%llue%d", static_cast<unsigned long long>(candidate), exponent);
                    if (floats::encode(std::strtod(buffer, nullptr), format) != magnitude) continue;
                    const auto distance = std::fabs(std::strtold(buffer, nullptr) - static_cast<long double>(value));
                    // Two adjacent candidates tie exactly when the value is
                    // their midpoint, (2c - 1) * 5 * 10^(exponent - 1).
                    bool tie = false;
                    if (best_distance >= 0 && best + 1 == candidate) {
                        std::snprintf(buffer, sizeof buffer, "%llue%d",
                                      static_cast<unsigned long long>((2 * candidate - 1) * 5), exponent - 1);
                        tie = std::strtod(buffer, nullptr) == value;
                    }
                    if (best_distance < 0 || (tie ? candidate % 2 == 0 : distance < best_distance)) {
                        best_distance = distance;
                        best = candidate;
                    }
                }
                if (best_distance >= 0) {
                    auto digits = std::to_string(best);
                    const auto leading = exponent + static_cast<int>(digits.size()) - 1;
                    scientific = digits.substr(0, 1) + (digits.size() > 1 ? "." + digits.substr(1) : "") + "e" +
                                 std::to_string(leading);
                }
            }
        }
        const auto e = scientific.find('e');
        std::string digits = scientific.substr(0, e);
        digits.erase(std::remove(digits.begin(), digits.end(), '.'), digits.end());
        const int exponent = std::stoi(scientific.substr(e + 1));
        while (digits.size() > 1 && digits.back() == '0') digits.pop_back();
        if (exponent < -4 || exponent >= 16) {
            return sign + digits.substr(0, 1) + "." + (digits.size() == 1 ? "0" : digits.substr(1)) + "e" +
                   std::to_string(exponent);
        }
        if (exponent < 0) return sign + "0." + std::string(static_cast<std::size_t>(-exponent - 1), '0') + digits;
        const auto split = static_cast<std::size_t>(exponent + 1);
        if (split >= digits.size()) return sign + digits + std::string(split - digits.size(), '0') + ".0";
        return sign + digits.substr(0, split) + "." + digits.substr(split);
    }

    SymbolId owner_class(const Frame& frame) const {
        return frame.function == no_symbol ? no_symbol : symbol(frame.function).owner;
    }

    // Construction order (Object lifecycle): the base, then this class's
    // field initializers, then the rest of its declared constructor.
    void construct(SymbolId cls, SymbolId init, const Value& self, const std::vector<Value>& arguments,
                   const Span& site) {
        spend(site);
        if (depth_ >= limits_.depth) {
            throw Stop{Status::LimitReached, "call depth limit", site};
        }
        ++depth_;
        if (init == no_symbol) {
            if (const auto group = functions_by_owner_.find(cls); group != functions_by_owner_.end()) {
                const auto& functions = group->second;
                const auto zero_argument = std::ranges::find_if(functions, [&](SymbolId candidate) {
                    const auto& function = symbol(candidate);
                    return function.name == "init" && function.has_body && function.parameters.empty();
                });
                if (zero_argument != functions.end()) init = *zero_argument;
            }
        }
        const auto base = symbol(cls).base;
        const bool has_base_initializer = base != no_symbol && symbol(base).name != "$class";
        Frame frame;
        frame.self = self;
        frame.function = init;
        if (init != no_symbol) {
            const auto& parameters = symbol(init).parameters;
            for (std::size_t i = 0; i < parameters.size() && i < arguments.size(); ++i) {
                frame.locals[parameters[i]] = arguments[i];
            }
            const auto& body = bodies_.at(init)->instructions;
            std::size_t start = 0;
            while (start < body.size() && reference_preparation(body[start]) == ReferencePreparation::Parameter) {
                run_statement(body[start], frame);
                ++start;
            }
            if (has_base_initializer && start < body.size()) {
                run_statement(body[start], frame);
                ++start;
            }
            initialize_fields(cls, self);
            for (std::size_t i = start; i < body.size(); ++i) {
                if (run_statement(body[i], frame) == Flow::Return) {
                    break;
                }
            }
        } else {
            if (has_base_initializer) {
                construct(base, no_symbol, self, {}, site);
            }
            initialize_fields(cls, self);
        }
        --depth_;
    }

    void prepare_reference_fields(SymbolId cls, const Value& self) {
        if (reference_fields_.empty() || cls == no_symbol) return;
        prepare_reference_fields(symbol(cls).base, self);
        const auto found = reference_fields_.find(cls);
        if (found == reference_fields_.end()) return;
        Frame frame;
        frame.self = self;
        for (const auto* preparation : found->second) run_statement(*preparation, frame);
    }

    void initialize_fields(SymbolId cls, const Value& self) {
        const auto found = field_initializers_.find(cls);
        if (found == field_initializers_.end()) {
            return;
        }
        Frame frame;
        frame.self = self;
        for (const auto* initializer : found->second) {
            run_statement(*initializer, frame);
        }
    }

    // Cleanup runs from the most derived class toward its bases.
    void destruct(SymbolId cls, const Value& self, const Span& site) {
        const auto cleanup = own_member(cls, "deinit");
        if (cleanup != no_symbol && symbol(cleanup).kind == SymbolKind::Function && symbol(cleanup).has_body) {
            invoke(cleanup, no_symbol, {}, site, self);
        }
        if (symbol(cls).base != no_symbol) {
            destruct(symbol(cls).base, self, site);
        }
    }

    Value binary(const IrNode& node, const Value& left, const Value& right) {
        const auto op = binary_op(node.text);
        if (left.kind == Value::Kind::Reference && right.kind == Value::Kind::Reference && (op == BinaryOp::Equal || op == BinaryOp::NotEqual)) {
            if (limits_.cells && left.handle != nil_handle && right.handle != nil_handle)
                unsupported(node, "object identity is unavailable at compile time");
            // Class references compare by identity; two nils are equal.
            return bool_value((left.handle == right.handle) == (op == BinaryOp::Equal));
        }
        if (left.kind == Value::Kind::String && right.kind == Value::Kind::String && (op == BinaryOp::Equal || op == BinaryOp::NotEqual)) {
            return bool_value((left.text == right.text) == (op == BinaryOp::Equal));
        }
        if (left.kind == Value::Kind::Bool && right.kind == Value::Kind::Bool && (op == BinaryOp::Equal || op == BinaryOp::NotEqual)) {
            return bool_value((left.boolean == right.boolean) == (op == BinaryOp::Equal));
        }
        if (left.kind == Value::Kind::Variant && right.kind == Value::Kind::Variant && (op == BinaryOp::Equal || op == BinaryOp::NotEqual)) {
            return bool_value((left.symbol == right.symbol) == (op == BinaryOp::Equal));
        }
        if (left.kind == Value::Kind::String && right.kind == Value::Kind::String && op == BinaryOp::Add) {
            Value result = left;
            allocate(node, left.text.size() + right.text.size());
            result.text.append(right.text.str());
            return result;
        }
        if (left.kind == Value::Kind::Float && right.kind == Value::Kind::Float) {
            const auto format = float_of(left.type, node);
            const auto a = left.magnitude;
            const auto b = right.magnitude;
            if (op == BinaryOp::Equal) return bool_value(floats::compare(floats::Compare::Equal, a, b, format));
            if (op == BinaryOp::NotEqual) return bool_value(floats::compare(floats::Compare::NotEqual, a, b, format));
            if (op == BinaryOp::Less) return bool_value(floats::compare(floats::Compare::Less, a, b, format));
            if (op == BinaryOp::LessEqual) return bool_value(floats::compare(floats::Compare::LessEqual, a, b, format));
            if (op == BinaryOp::Greater) return bool_value(floats::compare(floats::Compare::Greater, a, b, format));
            if (op == BinaryOp::GreaterEqual) return bool_value(floats::compare(floats::Compare::GreaterEqual, a, b, format));
            const auto operation = op == BinaryOp::Add   ? floats::Op::Add
                                   : op == BinaryOp::Subtract ? floats::Op::Subtract
                                   : op == BinaryOp::Multiply ? floats::Op::Multiply
                                               : floats::Op::Divide;
            return float_value(node.type, floats::binary(operation, a, b, format));
        }
        if (left.kind != Value::Kind::Integer || right.kind != Value::Kind::Integer) {
            unsupported(node, "binary operation on these operands");
        }
        if (op == BinaryOp::And) return word_value(node, word(left) & word(right));
        if (op == BinaryOp::Or) return word_value(node, word(left) | word(right));
        if (op == BinaryOp::Xor) return word_value(node, word(left) ^ word(right));
        if (op == BinaryOp::ShiftLeft || op == BinaryOp::ShiftRight) {
            if (left.type.bits() == 0) {
                unsupported(node, "shift of " + left.type->name);
            }
            const auto count = right.magnitude;
            if (right.negative || count >= left.type.bits()) {
                trap(node, 1, "shift count out of range");
            }
            if (op == BinaryOp::ShiftLeft) {
                return word_value(node, word(left) << count);
            }
            const auto divisor = U64{1} << count;
            const auto rounded = left.magnitude / divisor +
                (left.negative && left.magnitude % divisor != 0 ? 1 : 0);
            return integer_value(node.type, left.negative, rounded);
        }
        const auto a = exact(left);
        const auto b = exact(right);
        const int order = compare(a, b);
        if (op == BinaryOp::Equal) return bool_value(order == 0);
        if (op == BinaryOp::NotEqual) return bool_value(order != 0);
        if (op == BinaryOp::Less) return bool_value(order < 0);
        if (op == BinaryOp::LessEqual) return bool_value(order <= 0);
        if (op == BinaryOp::Greater) return bool_value(order > 0);
        if (op == BinaryOp::GreaterEqual) return bool_value(order >= 0);
        if (op == BinaryOp::Add) return arithmetic_result(node, add(a, b));
        if (op == BinaryOp::Subtract) return arithmetic_result(node, add(a, negated(b)));
        if (op == BinaryOp::Multiply) return arithmetic_result(node, multiply(a, b));
        if (op == BinaryOp::Divide || op == BinaryOp::Remainder) {
            if (b.magnitude == 0) {
                trap(node, 1, "division by zero");
            }
            // Truncating division on magnitudes; the remainder takes the
            // dividend's sign.
            if (op == BinaryOp::Divide) {
                return arithmetic_result(node, normalized({a.negative != b.negative, a.magnitude / b.magnitude, false}));
            }
            return arithmetic_result(node, normalized({a.negative, a.magnitude % b.magnitude, false}));
        }
        unsupported(node, "binary operator " + node.text);
    }
};

namespace {

std::unique_ptr<IrProgram> materialized_copy(const IrProgram& program) {
    if (std::ranges::none_of(program.symbols, [](const IrSymbol& symbol) {
            return symbol.kind == SymbolKind::Class && is_primitive_reference(symbol.type);
        })) return {};
    auto result = std::make_unique<IrProgram>(program);
    materialize_reference_storage(*result);
    return result;
}

} // namespace

Evaluator::Evaluator(const IrProgram& program, Limits limits)
    : materialized_(materialized_copy(program)), program_(materialized_ ? *materialized_ : program), limits_(limits) {}

Evaluator::~Evaluator() = default;

const Heap& Evaluator::heap() const { return closed_->heap(); }

std::vector<Outcome> Evaluator::initialize() {
    // Modules.md, Initialization: literal globals hold their values first.
    // Then the files run, each after the files it imports (ties in program
    // order), and each file's initializers and statements run in source
    // order.
    const auto& symbols = program_.symbols;
    const auto file_of = [&](SymbolId id) {
        while (id != no_symbol && symbols.at(id).kind != SymbolKind::File) {
            id = symbols.at(id).owner;
        }
        return id;
    };
    const auto literal = [&](const IrNode& node) {
        return node.op == IrOp::Integer || node.op == IrOp::Float || node.op == IrOp::Boolean ||
               node.op == IrOp::String || node.op == IrOp::Nil ||
               (node.op == IrOp::Reference && symbols.at(node.symbol).kind == SymbolKind::Variant);
    };
    std::vector<SymbolId> files;
    std::vector<SymbolId> order_storage;
    std::map<SymbolId, std::vector<SymbolId>> imports;
    for (SymbolId id = 0; id < symbols.size(); ++id) {
        if (symbols[id].kind == SymbolKind::File) {
            files.push_back(id);
        } else if (symbols[id].kind == SymbolKind::Import && symbols[id].type.symbol != no_symbol) {
            const auto target = file_of(symbols[id].type.symbol);
            if (target != no_symbol && target != file_of(id)) {
                imports[file_of(id)].push_back(target);
            }
        }
    }
    // Files that import each other (a cycle, possibly through other files)
    // start together once every file the cycle imports from outside it has
    // run; within the cycle they keep program order.
    const auto reaches = [&](SymbolId from, SymbolId to) {
        std::vector<SymbolId> stack{from};
        std::vector<SymbolId> seen;
        while (!stack.empty()) {
            const auto current = stack.back();
            stack.pop_back();
            for (const auto next : imports[current]) {
                if (next == to) return true;
                if (std::find(seen.begin(), seen.end(), next) == seen.end()) {
                    seen.push_back(next);
                    stack.push_back(next);
                }
            }
        }
        return false;
    };
    const auto together = [&](SymbolId a, SymbolId b) { return a == b || (reaches(a, b) && reaches(b, a)); };
    const auto done = [&](SymbolId file) { return std::find(order_storage.begin(), order_storage.end(), file) != order_storage.end(); };
    auto& order = order_storage;
    while (order.size() < files.size()) {
        const auto before = order.size();
        for (const auto file : files) {
            if (done(file)) continue;
            std::vector<SymbolId> cycle;
            for (const auto member : files) {
                if (!done(member) && together(file, member)) cycle.push_back(member);
            }
            const bool ready = std::all_of(cycle.begin(), cycle.end(), [&](SymbolId member) {
                return std::all_of(imports[member].begin(), imports[member].end(),
                                   [&](SymbolId dependency) { return done(dependency) || together(file, dependency); });
            });
            if (ready) {
                order.insert(order.end(), cycle.begin(), cycle.end());
                break;
            }
        }
        if (order.size() == before) {
            throw std::logic_error("no file is ready to initialize");
        }
    }

    Machine machine(program_, limits_, {}, {});
    std::vector<Outcome> outcomes;
    struct Item {
        const IrNode* node;
        SymbolId owner;
    };
    std::vector<Item> literals;
    std::vector<Item> reference_boxes;
    std::vector<Item> reference_values;
    std::vector<std::pair<SymbolId, std::vector<Item>>> steps;
    for (const auto file : order) {
        std::vector<Item> items;
        for (const auto& body : program_.bodies) {
            const auto kind = symbols.at(body.owner).kind;
            if ((kind != SymbolKind::File && kind != SymbolKind::Module) || file_of(body.owner) != file) {
                continue;
            }
            for (const auto& instruction : body.instructions) {
                Item item{&instruction, kind == SymbolKind::Module ? body.owner : no_symbol};
                if (instruction.op == IrOp::Initialize && !instruction.operands.empty() &&
                    literal(instruction.operands.front())) {
                    literals.push_back(item);
                } else {
                    switch (reference_preparation(instruction)) {
                    case ReferencePreparation::GlobalBox: reference_boxes.push_back(item); break;
                    case ReferencePreparation::GlobalValue: reference_values.push_back(item); break;
                    default: items.push_back(item); break;
                    }
                }
            }
        }
        std::stable_sort(items.begin(), items.end(),
                         [](const Item& a, const Item& b) { return a.node->span.offset < b.node->span.offset; });
        steps.emplace_back(file, std::move(items));
    }
    for (const auto& item : literals) {
        outcomes.push_back(machine.run_body({item.owner, {*item.node}}, item.owner));
    }
    for (const auto* preparations : {&reference_boxes, &reference_values})
        for (const auto& item : *preparations)
            outcomes.push_back(machine.run_body({item.owner, {*item.node}}, item.owner));
    for (const auto& [file, items] : steps) {
        for (const auto& item : items) {
            outcomes.push_back(machine.run_body({item.owner, {*item.node}}, item.owner));
            if (outcomes.back().status != Status::Returned) {
                break;
            }
        }
    }
    initial_globals_ = machine.globals();
    initial_heap_ = std::make_shared<const Heap>(machine.heap());
    return outcomes;
}

Outcome Evaluator::call(SymbolId function, const std::vector<Value>& arguments) {
    Machine machine(program_, limits_, initial_globals_, initial_heap_ ? *initial_heap_ : Heap{});
    return machine.call(function, arguments);
}

Outcome Evaluator::call_entry(SymbolId function) {
    Machine machine(program_, limits_, initial_globals_, initial_heap_ ? *initial_heap_ : Heap{});
    return machine.call_entry(function);
}

Outcome Evaluator::evaluate(const IrNode& expression) {
    // A closed expression cannot write globals, so one machine is reused.
    if (!closed_) {
        closed_ = std::make_unique<Machine>(program_, limits_, std::map<SymbolId, Value>{}, Heap{});
    }
    return closed_->evaluate_closed(expression);
}

} // namespace neura::reference
