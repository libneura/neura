#pragma once

// In-memory model of an NVR 1.0 image. The writer encodes this model and the
// loader decodes and validates it, so both sides share one definition of the
// records in docs/runtime/NVR.md.

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <memory_resource>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace neura::nvr {

inline constexpr std::uint32_t absent = 0xffffffffU;
inline constexpr std::uint16_t major_version = 1;
// The highest minor version of major version 1 that this code reads and
// writes.
inline constexpr std::uint16_t minor_version = 21;
// The last minor version Neura 0.3.0 released. Neura 0.3.1 added 1.10 to
// 1.18 one feature at a time and released only 1.18: the definitions of
// 1.10 to 1.17 changed while 0.3.1 was developed, and only its development
// builds wrote them (docs/runtime/NVR.md, Released versions).
inline constexpr std::uint16_t released_minor_version = 9;
inline constexpr std::uint16_t first_post_030_minor = 18;
inline constexpr std::uint16_t step_limits_minor_version = 19;
// The minor version in which scope-enter may carry a step budget operand
// (docs/runtime/NVR.md, "Scheduler operations"): an endpoint's .MaxSteps.
inline constexpr std::uint16_t scope_budget_minor_version = 20;
// The minor version in which ConcatText also takes integers, each as its
// decimal text (docs/runtime/NVR.md, "Text concatenation").
inline constexpr std::uint16_t number_concat_minor_version = 21;

// Whether the loader accepts an image of `minor`: a minor that 0.3.0
// released, or one since 1.18. An image of 1.10 to 1.17 is refused at its
// header.
constexpr bool readable_minor_version(std::uint16_t minor) {
    return minor <= released_minor_version || (minor >= first_post_030_minor && minor <= minor_version);
}

// The minor version that adds the class hook operations HookEnter and
// HookLeave and the extended reference state forms (docs/design/Hooks030.md).
// Images of 1.8 and 1.9, which 0.3.0 released, keep them.
inline constexpr std::uint16_t hooks_minor_version = 8;
// The minor version that adds ConcatText, the one-allocation string chain
// (docs/design/Expressions030.md, String chains).
inline constexpr std::uint16_t concat_minor_version = 9;
inline constexpr std::uint16_t append_run_minor_version = 10;
inline constexpr std::uint16_t pointer_minor_version = 11;
// The minor version that adds RetainObjectStorage, the private storage handle
// of an object that a shared pointer owns.
inline constexpr std::uint16_t object_storage_minor_version = 12;
// The minor version that adds RegisterSoftCell, the soft-pointer cell that
// the runtime clears when the heap limit would otherwise be exceeded.
inline constexpr std::uint16_t soft_minor_version = 13;
// The minor version that adds started host requests: the scheduler
// operations request-start, request-wait, request-take and request-cancel
// (26 to 29) and the select arm kind Request (4).
inline constexpr std::uint16_t started_request_minor_version = 14;
// The minor version that adds the trap reasons NilReference and
// AbsentOptional, the unwrap of an absent optional.
inline constexpr std::uint16_t optional_minor_version = 15;
// The minor version in which class hooks are gone (0.3.1): an image of it
// holds neither a hook operation nor an extended reference state form.
inline constexpr std::uint16_t no_hooks_minor_version = 16;
// The minor version that adds the RECD section of record descriptors
// (records.hpp), which an image of this version has.
inline constexpr std::uint16_t record_descriptors_minor_version = 17;
// The minor version from which the NAME section marks a word that holds a
// `char` (names.hpp, char_name_marker). A tool shows such a word as a
// character only in an image of this version or later; the loader does not
// read NAME, so the version is all that changes for execution.
inline constexpr std::uint16_t char_names_minor_version = 18;
inline constexpr std::uint32_t graph_profile = 1;

enum class TypeKind : std::uint8_t {
    Void = 0, Bool = 1, Unsigned = 2, Signed = 3, Text = 4, Bytes = 5, Object = 6, Array = 7, List = 8,
    // NVR 1.1: IEEE 754 binary16, binary32, or binary64 by width, and
    // bfloat16 (width 16).
    Float = 9, BFloat = 10,
    // NVR 1.7. A fixed run of typed words stored inline in an array or list:
    // `reference` is a layout (no parent, no interfaces, two to
    // max_aggregate_components fields) that lists the component types. It is
    // valid only as the element type of an Array or List.
    Aggregate = 11
};

inline constexpr std::size_t max_aggregate_components = 64;

struct Type {
    TypeKind kind = TypeKind::Void;
    // Width in bits for Unsigned, Signed, Float, and BFloat; zero otherwise.
    std::uint8_t width = 0;
    // Layout for Object and Aggregate, element type for Array and List; zero
    // otherwise.
    std::uint32_t reference = 0;

    bool operator==(const Type&) const = default;
};

struct Constant {
    std::uint32_t type = 0;
    std::vector<std::uint8_t> payload;

    bool operator==(const Constant&) const = default;
};

struct Layout {
    std::uint32_t parent = absent;
    std::vector<std::uint32_t> fields;
    std::vector<std::uint32_t> interfaces{};

    bool operator==(const Layout&) const = default;
};

// NVR 1.7: a non-nil constant of a fieldless object layout.
inline bool is_static_object_constant(const Type& type, const Constant& value) {
    return type.kind == TypeKind::Object && value.payload.size() == 1 && value.payload.front() == 1;
}

struct Global {
    std::uint32_t type = 0;
    std::uint32_t initializer = absent;

    bool operator==(const Global&) const = default;
};

enum class Activation : std::uint8_t { Identity = 0, Relu = 1 };

struct Edge {
    std::uint32_t source = 0;
    std::int64_t weight = 0;

    bool operator==(const Edge&) const = default;
};

// A node's edges and a graph's nodes come from the default resource, except in
// a loaded image, whose loader cuts every list from Image::graph_storage.
// Copies use the default resource again.
struct Node {
    Activation activation = Activation::Identity;
    std::int64_t bias = 0;
    std::pmr::vector<Edge> edges;

    bool operator==(const Node&) const = default;
};

struct Graph {
    std::uint32_t input_lanes = 0;
    std::pmr::vector<Node> nodes;
    std::vector<std::uint32_t> outputs;

    bool operator==(const Graph&) const = default;
};

enum class ValueKind : std::uint8_t { Slot = 0, Constant = 1, Lanes = 2 };

struct Value {
    ValueKind kind = ValueKind::Slot;
    std::uint32_t type = 0;
    std::uint32_t index = 0;

    bool operator==(const Value&) const = default;
};

struct Assignment {
    std::uint32_t slot = 0;
    Value value;

    bool operator==(const Assignment&) const = default;
};

enum class ExitKind : std::uint8_t {
    Continue = 0, Call = 1, Return = 2, State = 3, Host = 4, Trap = 5,
    // NVR 1.2. Program failure with one text argument.
    MessageTrap = 6,
    // NVR 1.5.
    Scheduler = 7
};

inline constexpr std::uint8_t scheduler_poll_bit = 0x80;

// Scheduler operations (docs/runtime/NVR.md, "Scheduler operations").
enum class SchedulerOp : std::uint8_t {
    ScopeEnter = 0, ScopeExit = 1, Spawn = 2, Join = 3, IsFinished = 4,
    // Cancellation: a scope's signal and deadline, and the running task's context.
    ScopeCancel = 5, ScopeIsCancelled = 6, ScopeSetDeadline = 7, ScopeDeadline = 8,
    TaskCancelled = 9, TaskDeadline = 10,
    // The value a receive or a selected join left for the task.
    Take = 11,
    ChannelOpen = 12, ChannelSend = 13, ChannelReceive = 14, ChannelTrySend = 15, ChannelTryReceive = 16,
    ChannelClose = 17,
    TimerOpen = 18, TimerWait = 19,
    Select = 20,
    // A guard owns one value; a task enters to get exclusive use of it.
    GuardOpen = 21, GuardEnter = 22, GuardExit = 23,
    // An isolated item of a parallel map: start it, then finish it for its
    // result. The target of a start is the function the item runs.
    ParallelStart = 24, ParallelFinish = 25,
    // NVR 1.14. A started host request: start it without parking (the
    // target is the import), wait for it, take its success value (the
    // target is the value's type), ask to cancel it, or drop it. The handle
    // is the request's sequence number plus 1; 0 names no request.
    RequestStart = 26, RequestWait = 27, RequestTake = 28, RequestCancel = 29, RequestDrop = 30
};

inline constexpr std::uint8_t scheduler_op_count = 31;

inline constexpr std::array<std::string_view, scheduler_op_count> scheduler_op_names{
    "scope-enter", "scope-exit", "spawn", "join", "is-finished",
    "scope-cancel", "scope-is-cancelled", "scope-set-deadline", "scope-deadline",
    "task-cancelled", "task-deadline", "take",
    "channel-open", "channel-send", "channel-receive", "channel-try-send", "channel-try-receive", "channel-close",
    "timer-open", "timer-wait", "select",
    "guard-open", "guard-enter", "guard-exit",
    "parallel-start", "parallel-finish",
    "request-start", "request-wait", "request-take", "request-cancel", "request-drop",
};

inline constexpr bool is_request_operation(SchedulerOp operation) {
    return operation >= SchedulerOp::RequestStart && operation <= SchedulerOp::RequestDrop;
}

// The uint32 result of an operation that can park or find nothing to do.
enum class SchedulerOutcome : std::uint32_t { Done = 0, Closed = 1, Cancelled = 2, Full = 3, Empty = 4 };

// The kinds of a select arm, each a uint32 constant that begins the arm's
// arguments: a receive and a timer wait take the object, a send the object
// and the value, a join the task, and a request (NVR 1.14) the uint64 handle
// of a started host request.
enum class SelectArm : std::uint32_t { Receive = 0, Send = 1, Join = 2, Timer = 3, Request = 4 };
inline constexpr std::uint32_t select_arm_count = 5;

// The deadline of a scope or task that has none.
inline constexpr std::int64_t no_deadline = INT64_MAX;

enum class StateOp : std::uint8_t {
    AllocateObject = 0, ReadTag = 1, ReadField = 2, WriteField = 3, FreeObject = 4,
    ReadGlobal = 5, WriteGlobal = 6, AllocateCollection = 7, ReadLength = 8, ReadElement = 9,
    WriteElement = 10, AppendElement = 11, RemoveElement = 12, ConstructText = 13,
    // NVR 1.1.
    ReadVersion = 14,
    // NVR 1.2.
    TextSlice = 15, TextFromUtf8 = 16, TextEqual = 17,
    ClassHash = 18, ClassText = 19, ClassIs = 20, ClassCast = 21, ScalarText = 22,
    // NVR 1.3.
    RepeatCollection = 23,
    // NVR 1.6. A call of a built-in C kernel; the immediate is its KERN index.
    Kernel = 24,
    // NVR 1.7. A component of one element of an array or list of aggregates;
    // the immediate is the component index.
    ReadComponent = 25, WriteComponent = 26,
    // NVR 1.7. Storage regions (docs/design/Storage030.md, "Regions"):
    // EnterRegion gives a uint64 region token; ReleaseRegion(token) frees what
    // the region owns; RegionObject(token), RegionCollection(token, elements...)
    // and RegionRepeat(token, length, words...) allocate as AllocateObject,
    // AllocateCollection and RepeatCollection do, into the region;
    // MoveToRegion(entry, token) moves an entry and what it reaches in the same
    // region to an enclosing region.
    EnterRegion = 27, ReleaseRegion = 28, RegionObject = 29, RegionCollection = 30, RegionRepeat = 31,
    MoveToRegion = 32,
    // Class hooks (hooks_minor_version; docs/design/Hooks030.md, Recursion):
    // HookEnter(policy, handle) opens an event of kind `immediate` (0 get,
    // 1 set) on the task's stack of active events; HookLeave closes the
    // newest one, which the same frame opened. A hidden hook function runs
    // them first and last. Only images before no_hooks_minor_version hold
    // them, and the numbers are never reused.
    HookEnter = 33, HookLeave = 34,
    // NVR 1.9 (concat_minor_version). ConcatText(text, text, ...) is the
    // text of its two or more text arguments in order, built with one
    // allocation of the total length; immediate zero. Since NVR 1.21 an
    // argument may be an integer, which stands for its decimal text.
    ConcatText = 35,
    // NVR 1.10. Keeps the ordinary append continuation, replacing the
    // current loop index with the last index appended by the run.
    AppendRun = 36,
    // NVR 1.11. Produces a managed handle to a Cell's existing object
    // storage, with its own reachability and without copying its fields.
    RetainCellStorage = 37,
    // NVR 1.12. Produces a private managed handle to a class instance's
    // existing storage, as RetainCellStorage does for a Cell.
    RetainObjectStorage = 38,
    // NVR 1.13. Registers a soft-pointer cell: an object of exactly three
    // fields, the target (any type), the bool `armed`, and the bool
    // `present`; another operand traps with InvalidHandle. When an
    // allocation would exceed the heap limit after a collection, the runtime
    // clears every armed cell (the target to nil when it is a reference,
    // `armed` and `present` to false), collects again, and traps only if the
    // request still does not fit. The result is the operand.
    RegisterSoftCell = 39
};

enum class AppendRunKind : std::uint32_t {
    Repeat = 0, ByteRange = 1, TextRange = 2, TextFieldRange = 3, TextQuadRange = 4
};

inline constexpr std::uint8_t state_op_count = 40;

// The most events a task can have open at once.
inline constexpr std::size_t max_hook_events = 64;

inline constexpr bool is_hook_operation(StateOp operation) {
    return operation == StateOp::HookEnter || operation == StateOp::HookLeave;
}

inline constexpr bool has_nil_checked_receiver(StateOp operation) {
    return operation == StateOp::ReadTag || operation == StateOp::ReadField ||
           operation == StateOp::WriteField;
}

// Reserved token of execution-lifetime static storage (NVR 1.7).
inline constexpr std::uint64_t static_region_token = UINT64_MAX;

// Whether `operation` is one of the NVR 1.7 region operations.
inline constexpr bool is_region_operation(StateOp operation) {
    return operation >= StateOp::EnterRegion && operation <= StateOp::MoveToRegion;
}

enum class TrapReason : std::uint32_t {
    Arithmetic = 1, Bounds = 2, ProgramFailure = 3, InvalidDispatch = 4,
    // NVR 1.1.
    ModifiedDuringIteration = 5,
    // NVR 1.11. A ListPointer lost its collection's structural version.
    StaleCollectionView = 6,
    // NVR 1.15 (optional_minor_version). The unwrap of an absent optional:
    // a one-word reference optional faults as a nil reference does, any
    // other optional with its own reason.
    NilReference = 7, AbsentOptional = 8
};

// One record for every exit kind. Fields that a kind does not use keep their
// default values; the writer emits only the fields listed for the kind.
struct Exit {
    ExitKind kind = ExitKind::Continue;
    bool poll = false;
    std::vector<Assignment> assignments;
    SchedulerOp scheduler = SchedulerOp::ScopeEnter;
    // Call and Spawn: function index. Host: import index.
    std::uint32_t target = 0;
    // State operation code and immediate.
    StateOp operation = StateOp::AllocateObject;
    std::uint32_t immediate = 0;
    // Call, State, Host, and Scheduler arguments. Return holds its values here: one per
    // result word, so none for a void function. MessageTrap has one text.
    std::vector<Value> arguments;
    // Call, State, and Scheduler result slot, Host success slot.
    std::uint32_t result_slot = absent;
    // Continue, Call, State, and Scheduler resume block, Host success block.
    std::uint32_t resume = 0;
    // Host error slot and block.
    std::uint32_t error_slot = absent;
    std::uint32_t error_resume = 0;
    // Trap reason.
    std::uint32_t reason = 0;
    // Optional NILP hint. The heap lookup and its failure path still apply.
    bool receiver_non_nil = false;

    bool operator==(const Exit&) const = default;
};

// NVR 1.8 can read an unwritten field/global with a typed fallback, commit
// a consecutive run of words in one transition, or check a nil cast's policy.
// These forms of class hooks exist only before no_hooks_minor_version, and
// their argument counts keep that meaning.
inline bool extended_reference_state(const Exit& exit) {
    switch (exit.operation) {
    case StateOp::ReadField: case StateOp::ClassCast: return exit.arguments.size() > 1;
    case StateOp::ReadGlobal: return !exit.arguments.empty();
    case StateOp::WriteField: return exit.arguments.size() > 2;
    case StateOp::WriteGlobal: return exit.arguments.size() > 1;
    case StateOp::WriteComponent: return exit.arguments.size() > 3;
    default: return false;
    }
}

struct Block {
    std::uint32_t graph = 0;
    std::vector<Value> inputs;
    std::uint32_t selector_start = 0;
    std::vector<Exit> exits;

    bool operator==(const Block&) const = default;
};

struct Function {
    std::uint32_t parameter_count = 0;
    std::uint32_t result_type = 0;
    // Types of the result words after the first (1.7). Empty is the single
    // word, or void, of every earlier version; a function with more words
    // has a nonvoid result_type and no void word.
    std::vector<std::uint32_t> more_results;
    std::vector<std::uint32_t> frame_types;
    std::vector<Block> blocks;
    // STEP (1.19). Zero means that this frame adds no limit of its own.
    std::uint64_t max_steps = 0;

    bool operator==(const Function&) const = default;
};

struct Import {
    std::string name;
    std::uint32_t interface_version = 0;
    std::vector<std::uint32_t> parameter_types;
    std::uint32_t success_type = 0;
    std::uint32_t error_type = 0;

    bool operator==(const Import&) const = default;
};

// NVR 1.4. A function the runtime may call while a host request is in
// progress, named like an import: a host service delivers the arguments and
// receives the result (Std.DynamicForeign upcalls).
struct Callback {
    std::string name;
    std::uint32_t interface_version = 0;
    std::uint32_t function = 0;

    bool operator==(const Callback&) const = default;
};

// NVR 1.4. A shared object linked from C imports. A runner loads it only for
// neura.ffi.library.embedded, and only on the target it names.
struct NativeLibrary {
    std::string triple;
    std::vector<std::uint8_t> object;
    // The symbols the image's C imports use, in ascending byte order.
    std::vector<std::string> symbols;

    bool operator==(const NativeLibrary&) const = default;
};

// NVR 1.6. A built-in C kernel the image calls (docs/runtime/Kernels.md): its
// name and ABI version, and the Neura signature its kernel exits use, in
// image types. A runtime runs the image only when its kernel table has every
// entry with that signature.
struct KernelEntry {
    std::string name;
    std::uint32_t abi_version = 0;
    std::vector<std::uint32_t> parameter_types;
    std::uint32_t result_type = 0;

    bool operator==(const KernelEntry&) const = default;
};

struct SourceLocation {
    std::uint32_t function = 0;
    std::uint32_t block = 0;
    std::string path;
    std::uint32_t line = 1;
    std::uint32_t column = 1;

    bool operator==(const SourceLocation&) const = default;
};

// An optional section this code does not interpret, kept so that decoding
// and re-encoding an image preserves it.
struct RawSection {
    std::array<char, 4> tag{};
    std::vector<std::uint8_t> data;

    bool operator==(const RawSection&) const = default;
};

// A ConstPointer's backing storage in TRNS/1.11. A materialized primitive
// borrow puts the payload in a separate two-field box; its old owner word
// is lifetime evidence for the ordinary borrow and does not transfer.
struct TransferableCellLayout {
    std::uint32_t cell_layout = absent;
    std::uint32_t box_layout = absent;

    bool operator==(const TransferableCellLayout&) const = default;
};

struct Image {
    // The minor version recorded in the header. The writer emits at least
    // this version and raises it when the image uses a newer feature.
    std::uint16_t minor_version = 0;
    std::vector<Type> types;
    std::vector<Constant> constants;
    std::vector<Layout> layouts;
    std::vector<Global> globals;
    // What the node and edge lists of a loaded image's graphs are cut from:
    // one growing block in place of an allocation per neuron (a small
    // program's image has tens of thousands). It stands before `graphs`, which must go
    // first, and says nothing about what the image is: any two compare equal.
    // Graphs moved out of a loaded image must not outlive it; copies may.
    //
    // An image's members are assigned in order, so this one before the graphs
    // whose lists are still in its block. Neither assignment may let that
    // block go: a move hands it to the source, which is done with it only
    // after the old graphs are gone, and a copy keeps it, since the lists
    // assigned over stay where they are. A copy's own lists are on the heap.
    struct GraphStorage {
        std::shared_ptr<std::pmr::memory_resource> resource;
        GraphStorage() noexcept = default;
        GraphStorage(const GraphStorage&) noexcept {}
        GraphStorage(GraphStorage&&) noexcept = default;
        GraphStorage& operator=(const GraphStorage&) noexcept { return *this; }
        GraphStorage& operator=(GraphStorage&& other) noexcept {
            resource.swap(other.resource);
            return *this;
        }
        bool operator==(const GraphStorage&) const { return true; }
    };
    GraphStorage graph_storage;
    std::vector<Graph> graphs;
    std::vector<Import> imports;
    std::vector<Function> functions;
    std::uint32_t entry = 0;
    // NVR 1.4: the CALB and NATV sections, present only when used.
    std::vector<Callback> callbacks;
    std::optional<NativeLibrary> native_library;
    // NVR 1.5. Required TRNS table for scheduler exits and polls.
    std::optional<std::vector<std::uint32_t>> transferable_layouts;
    // TRNS in 1.11 lists the backing layouts used by transferable const
    // views. Ordinary handles of these layouts remain non-transferable.
    std::vector<TransferableCellLayout> transferable_cell_layouts;
    // NVR 1.6. Required KERN table, present exactly when the image has a
    // kernel exit.
    std::vector<KernelEntry> kernels;
    // The optional SMAP section. Absent when the image carries no source map.
    std::optional<std::vector<SourceLocation>> source_map;
    // Unknown optional sections in ascending tag order.
    std::vector<RawSection> other_sections;

    bool operator==(const Image&) const = default;
};

// The lowest minor version that can represent `image`.
std::uint16_t required_minor_version(const Image& image);
// The minor version `encode` writes for `image`: the version it declares,
// raised to the lowest readable version that can represent it.
std::uint16_t written_minor_version(const Image& image);
// Whether the image holds a class hook operation or an extended reference
// state form, which only images before no_hooks_minor_version may.
bool uses_class_hooks(const Image& image);
// Whether `exit` is a concat-text with a number among its arguments (NVR 1.21).
inline bool concatenates_a_number(const Image& image, const Exit& exit) {
    if (exit.kind != ExitKind::State || exit.operation != StateOp::ConcatText) return false;
    for (const auto& argument : exit.arguments) {
        if (argument.type < image.types.size() && image.types[argument.type].kind != TypeKind::Text) return true;
    }
    return false;
}
// Whether `exit` is a select with a Request arm (NVR 1.14).
bool selects_a_request(const Image& image, const Exit& exit);

// Whether the image has tasks: a TRNS table, a scheduler exit, or a poll.
bool concurrent_image(const Image& image);

// Whether any function of `image` uses a region operation (NVR 1.7). A run of
// such an image reports its peak stack cells.
bool uses_regions(const Image& image);

// Number of graph lanes a value of `type` occupies at the graph boundary.
unsigned lane_count(const Type& type);

// Number of selector lanes for a block with `exit_count` exits: the minimum
// number of bits that represents the highest exit index.
unsigned selector_lanes(std::size_t exit_count);

bool is_reference(TypeKind kind);

// The component types of `element_type` when it is an Aggregate (NVR 1.7), or
// null for any other type. The caller has a validated image.
inline const std::vector<std::uint32_t>* aggregate_components(const Image& image, std::uint32_t element_type) {
    if (element_type >= image.types.size() || image.types[element_type].kind != TypeKind::Aggregate) return nullptr;
    return &image.layouts[image.types[element_type].reference].fields;
}

// The component types of the elements of array or list type `collection`, or
// null when its elements are single words.
inline const std::vector<std::uint32_t>* collection_components(const Image& image, std::uint32_t collection) {
    if (collection >= image.types.size()) return nullptr;
    const auto& type = image.types[collection];
    if (type.kind != TypeKind::Array && type.kind != TypeKind::List) return nullptr;
    return aggregate_components(image, type.reference);
}

} // namespace neura::nvr
