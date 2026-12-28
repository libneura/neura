#include "fleet_tests.hpp"
#include "graph_test_support.hpp"

#include "nvm/layered.hpp"
#include "nvm/trace.hpp"
#include "nvm/trace_file.hpp"
#include "decompiler/assembly.hpp"

#include <array>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <optional>
#include <stdexcept>

namespace neura::testing {
namespace {

using namespace nvr;

Block step(Exit exit) {
    Block result;
    result.graph = 1;
    result.exits = {std::move(exit)};
    return result;
}

Block scheduler(SchedulerOp op, std::uint32_t target, std::vector<Value> arguments,
                std::uint32_t result, std::uint32_t resume) {
    Exit exit;
    exit.kind = ExitKind::Scheduler;
    exit.scheduler = op;
    exit.target = target;
    exit.arguments = std::move(arguments);
    exit.result_slot = result;
    exit.resume = resume;
    return step(std::move(exit));
}

Block console(Value argument, std::uint32_t error_slot, std::uint32_t resume, std::uint32_t on_error) {
    Exit exit;
    exit.kind = ExitKind::Host;
    exit.arguments = {argument};
    exit.resume = resume;
    exit.error_slot = error_slot;
    exit.error_resume = on_error;
    return step(std::move(exit));
}

Block returning(Value value) {
    Exit exit;
    exit.kind = ExitKind::Return;
    exit.arguments = {value};
    return step(std::move(exit));
}

Block trapping() {
    Exit exit;
    exit.kind = ExitKind::Trap;
    exit.reason = 3;
    return step(std::move(exit));
}

Block poll(std::uint32_t resume) {
    Exit exit;
    exit.poll = true;
    exit.resume = resume;
    return step(std::move(exit));
}

Value slot(std::uint32_t type, std::uint32_t index) { return {ValueKind::Slot, type, index}; }
Value constant(std::uint32_t type, std::uint32_t index) { return {ValueKind::Constant, type, index}; }

Image tasks_model() {
    auto image = hello_model();
    image.transferable_layouts.emplace();
    image.types.push_back({nvr::TypeKind::Unsigned, 64});
    image.graphs.push_back({0, {{Activation::Identity, 0, {}}}, {}});
    image.constants = {
        {2, {0, 0, 0, 0}}, {2, {7, 0, 0, 0}}, {3, {'R', '1'}}, {3, {'R', '2'}},
        {3, {'A', '1'}}, {3, {'A', '2'}}, {3, {'B'}},
    };
    auto& root = image.functions.front();
    root.frame_types = {4, 5, 6, 6, 2, 2, 1};
    root.blocks = {
        scheduler(SchedulerOp::ScopeEnter, 0, {}, absent, 1),
        scheduler(SchedulerOp::Spawn, 1, {}, 2, 2),
        scheduler(SchedulerOp::Spawn, 2, {}, 3, 3),
        scheduler(SchedulerOp::IsFinished, 0, {slot(6, 2)}, 6, 4),
        console(constant(3, 2), 1, 5, 10),
        scheduler(SchedulerOp::Join, 0, {slot(6, 2)}, 4, 6),
        scheduler(SchedulerOp::Join, 0, {slot(6, 2)}, 5, 7),
        scheduler(SchedulerOp::ScopeExit, 0, {}, absent, 8),
        console(constant(3, 3), 1, 9, 10),
        returning(slot(2, 5)),
        trapping(),
    };
    Function a;
    a.result_type = 2;
    a.frame_types = {5};
    a.blocks = {
        console(constant(3, 4), 0, 1, 4), poll(2),
        console(constant(3, 5), 0, 3, 4), returning(constant(2, 1)), trapping(),
    };
    Function b;
    b.result_type = 2;
    b.frame_types = {5};
    b.blocks = {console(constant(3, 6), 0, 1, 2), returning(constant(2, 0)), trapping()};
    image.functions.push_back(std::move(a));
    image.functions.push_back(std::move(b));
    return image;
}

} // namespace

NEURA_TEST(concurrency, fifo_scope_join_and_limits) {
    auto fixture = tasks_model();
    const auto image = nvr::load(nvr::encode(fixture));
    nvm::RunLimits limits;
    limits.profile = true;
    limits.task_quantum = 1;
    const auto first = run_captured(image, limits);
    check_equal(first.output, std::string("R1\nA1\nB\nA2\nR2\n"), "quantum rotates tasks at the poll");
    check_equal(first.result.status, 7, "second join reads the same child result");
    const auto second = run_captured(image, limits);
    check_same_run(second.result, first.result, "repeat from clean state");
    check_equal(second.output, first.output, "repeat console output");

    check_equal(run_captured(image).output, std::string("R1\nA1\nA2\nB\nR2\n"), "default quantum");
    limits.max_tasks = 2;
    const auto limited = run_captured(image, limits);
    check(limited.result.trap.kind == nvm::TrapKind::TaskLimit, "task limit counts the root");
    check_equal(nvm::exit_status(limited.result.trap), 137, "task limit exit status");
    check(limited.output.empty(), "limit precedes the root console request");

    auto& blocks = fixture.functions.front().blocks;
    blocks[4].exits.front().resume = 7;
    blocks[9] = returning(constant(2, 0));
    const auto implicit = run_captured(nvr::load(nvr::encode(fixture)));
    check_equal(implicit.output, std::string("R1\nA1\nA2\nB\nR2\n"), "scope exit waits without joins");
    check_equal(implicit.result.status, 0, "scope wait completes the root");
}

NEURA_TEST(concurrency, join_slot_must_match_the_child_result) {
    const auto expect_mismatch = [](const Image& fixture, std::string_view what) {
        const auto run = run_captured(nvr::load(nvr::encode(fixture)));
        check(run.result.trap.kind == nvm::TrapKind::InvalidTaskOperation &&
              run.result.trap.detail.find("join result does not match the task") != std::string::npos,
              std::string(what) + " is an invalid task operation");
        check_equal(nvm::exit_status(run.result.trap), 132, std::string(what) + " exit status");
        check_equal(run.output, std::string("R1\n"), std::string(what) + " faults before the join parks");
    };
    auto absent_slot = tasks_model();
    absent_slot.functions[0].blocks[5].exits.front().result_slot = absent;
    expect_mismatch(absent_slot, "an absent slot for an int32 child");

    auto void_child = tasks_model();
    void_child.functions[1].result_type = 0;
    Exit bare;
    bare.kind = ExitKind::Return;
    void_child.functions[1].blocks[3] = step(std::move(bare));
    expect_mismatch(void_child, "a slot for a void child");
}

NEURA_TEST(concurrency, task_frames_count_as_heap_cells_only_in_task_images) {
    const auto peak = [](const Image& fixture) {
        return run_captured(nvr::load(nvr::encode(fixture))).result.peak_heap_cells;
    };
    auto tasks = tasks_model();
    const auto base = peak(tasks);
    tasks.functions[1].frame_types.insert(tasks.functions[1].frame_types.end(), {5, 5, 5});
    check_equal(peak(tasks), base + 3, "each slot of a live child frame is one heap cell");

    auto serial = hello_model();
    const auto serial_base = peak(serial);
    serial.functions[0].frame_types.insert(serial.functions[0].frame_types.end(), {5, 5, 5});
    check_equal(peak(serial), serial_base, "frames of an image without TRNS are not heap cells");

    nvm::RunLimits limits;
    limits.max_heap_cells = base - 1;
    const auto bounded = run_captured(nvr::load(nvr::encode(tasks_model())), limits);
    check(bounded.result.trap.kind == nvm::TrapKind::HeapLimit, "task frames, records, and scopes reach the heap limit");
    limits.max_heap_cells = base;
    check_equal(run_captured(nvr::load(nvr::encode(tasks_model())), limits).result.status, 7,
                "the peak itself fits");
}

NEURA_TEST(concurrency, spawn_checks_the_actual_layout_of_transferred_objects) {
    // Layout 0 (marked) has an int32 field and a field of its own type;
    // layout 1 derives from it and is not marked.
    const auto model = [](std::uint32_t allocated, bool child_reads) {
        auto image = tasks_model();
        image.types.push_back({nvr::TypeKind::Object, 0, 0});
        image.layouts = {{absent, {2, 7}}, {0, {2, 7}}};
        image.transferable_layouts = std::vector<std::uint32_t>{0};
        Exit allocate;
        allocate.kind = ExitKind::State;
        allocate.operation = StateOp::AllocateObject;
        allocate.immediate = allocated;
        allocate.result_slot = 7;
        allocate.resume = 2;
        auto& root = image.functions.front();
        root.frame_types.push_back(7);
        root.blocks = {
            scheduler(SchedulerOp::ScopeEnter, 0, {}, absent, 1),
            step(std::move(allocate)),
            scheduler(SchedulerOp::Spawn, 3, {slot(7, 7)}, 2, 3),
            scheduler(SchedulerOp::ScopeExit, 0, {}, absent, 4),
            returning(constant(2, 0)),
        };
        Function child;
        child.parameter_count = 1;
        child.result_type = 0;
        child.frame_types = {7, 2};
        Exit done;
        done.kind = ExitKind::Return;
        if (child_reads) {
            Exit read;
            read.kind = ExitKind::State;
            read.operation = StateOp::ReadField;
            read.arguments = {slot(7, 0)};
            read.result_slot = 1;
            read.resume = 1;
            child.blocks = {step(std::move(read)), step(std::move(done))};
        } else {
            child.blocks = {step(std::move(done))};
        }
        image.functions.push_back(std::move(child));
        return nvr::load(nvr::encode(image));
    };
    check_equal(run_captured(model(0, false)).result.status, 0, "unset fields of a marked object do not block transfer");
    const auto read = run_captured(model(0, true));
    check(read.result.trap.kind == nvm::TrapKind::UninitializedField &&
          read.result.trap.detail.find("task 1 spawned at function 0 block 2 by task 0") != std::string::npos,
          "the child traps when it reads the unset field, not the parent at the spawn");
    const auto unmarked = run_captured(model(1, false));
    check(unmarked.result.trap.kind == nvm::TrapKind::InvalidTaskOperation &&
          unmarked.result.trap.detail.find("unmarked layout") != std::string::npos,
          "an object whose actual layout is unmarked is rejected at the spawn");
}

NEURA_TEST(concurrency, spawn_checks_every_object_a_transferred_object_reaches) {
    // The layouts of the test above. Object i has layout `layouts[i]`; a link sets
    // the second field of its first object to its second one. Object 0 is transferred.
    using Links = std::vector<std::pair<std::uint32_t, std::uint32_t>>;
    const auto spawn = [](const std::vector<std::uint32_t>& layouts, const Links& links) {
        auto image = tasks_model();
        image.types.push_back({nvr::TypeKind::Object, 0, 0});
        image.layouts = {{absent, {2, 7}}, {0, {2, 7}}};
        image.transferable_layouts = std::vector<std::uint32_t>{0};
        auto& root = image.functions.front();
        root.blocks = {scheduler(SchedulerOp::ScopeEnter, 0, {}, absent, 1)};
        const auto state = [&](StateOp operation, std::uint32_t immediate) {
            Exit exit;
            exit.kind = ExitKind::State;
            exit.operation = operation;
            exit.immediate = immediate;
            exit.resume = static_cast<std::uint32_t>(root.blocks.size()) + 1;
            return exit;
        };
        for (std::uint32_t object = 0; object < layouts.size(); ++object) {
            root.frame_types.push_back(7);
            auto allocate = state(StateOp::AllocateObject, layouts[object]);
            allocate.result_slot = 7 + object;
            root.blocks.push_back(step(std::move(allocate)));
        }
        for (const auto& [from, to] : links) {
            auto write = state(StateOp::WriteField, 1);
            write.arguments = {slot(7, 7 + from), slot(7, 7 + to)};
            root.blocks.push_back(step(std::move(write)));
        }
        const auto next = static_cast<std::uint32_t>(root.blocks.size());
        root.blocks.push_back(scheduler(SchedulerOp::Spawn, 3, {slot(7, 7)}, 2, next + 1));
        root.blocks.push_back(scheduler(SchedulerOp::ScopeExit, 0, {}, absent, next + 2));
        root.blocks.push_back(returning(constant(2, 0)));
        Function child;
        child.parameter_count = 1;
        child.result_type = 0;
        child.frame_types = {7};
        Exit done;
        done.kind = ExitKind::Return;
        child.blocks = {step(std::move(done))};
        image.functions.push_back(std::move(child));
        return run_captured(nvr::load(nvr::encode(image)));
    };
    const auto rejected = [&](const std::vector<std::uint32_t>& layouts, const Links& links) {
        const auto trap = spawn(layouts, links).result.trap;
        return trap.kind == nvm::TrapKind::InvalidTaskOperation &&
               trap.detail.find("unmarked layout") != std::string::npos;
    };
    check(rejected({0, 1}, {{0, 1}}), "the second object is checked");
    check(rejected({0, 0, 1}, {{0, 1}, {1, 2}}), "the third object is checked");
    // The check ends where objects reach each other, the first one included.
    check_equal(spawn({0}, {{0, 0}}).result.status, 0, "an object that holds itself");
    check_equal(spawn({0, 0}, {{0, 1}, {1, 0}}).result.status, 0, "two objects that hold each other");
    check_equal(spawn({0, 0, 0}, {{0, 1}, {1, 2}, {2, 1}}).result.status, 0, "a cycle behind the first object");
    check_equal(spawn({0, 0, 0}, {{0, 1}, {1, 2}, {2, 0}}).result.status, 0, "a cycle of three objects");
}

// An image whose root allocates one object per entry of `objects` (a layout
// each), writes the links (from object, field, to object) and spawns a child
// with object 0, whose static type is layout 0. `types` follow the seven of
// tasks_model: type 7 + i. Without a proof (nvr::proven_transfers) the
// scheduler visits every object, which an unreachable release of an object
// brings about, so each case runs with and without one.
namespace {

struct Transfer {
    std::vector<nvr::Type> types;
    std::vector<Layout> layouts;
    std::vector<std::uint32_t> marked;
    std::vector<std::uint32_t> objects;
    std::vector<std::array<std::uint32_t, 3>> links;
    // Object that the root frees before the spawn.
    std::optional<std::uint32_t> freed = std::nullopt;
    SchedulerOp hand_over = SchedulerOp::Spawn;
    // All objects belong to a region; or all but object 0 do, and the region
    // ends before the spawn.
    enum class Region { None, Live, Released } region = Region::None;
    // Object that is linked through a second name for its storage.
    std::optional<std::uint32_t> retained = std::nullopt;
    // Object that is registered as a soft-pointer cell.
    std::optional<std::uint32_t> soft = std::nullopt;
};

Image transfer_image(const Transfer& given, bool other_release = false) {
    auto image = tasks_model();
    image.types.insert(image.types.end(), given.types.begin(), given.types.end());
    image.layouts = given.layouts;
    image.transferable_layouts = given.marked;
    const auto type_of = [&](std::uint32_t layout) {
        for (std::uint32_t t = 7; t < image.types.size(); ++t) {
            if (image.types[t].kind == nvr::TypeKind::Object && image.types[t].reference == layout) return t;
        }
        throw std::logic_error("no type names the layout");
    };
    auto& root = image.functions.front();
    root.blocks = {scheduler(SchedulerOp::ScopeEnter, 0, {}, absent, 1)};
    const auto next = [&] { return static_cast<std::uint32_t>(root.blocks.size()) + 1; };
    const auto state = [&](StateOp operation, std::uint32_t immediate, std::vector<Value> arguments,
                           std::uint32_t result = absent) {
        Exit exit;
        exit.kind = ExitKind::State;
        exit.operation = operation;
        exit.immediate = immediate;
        exit.arguments = std::move(arguments);
        exit.result_slot = result;
        exit.resume = next();
        root.blocks.push_back(step(std::move(exit)));
    };
    // The value's slot has the static type; the others that of their object.
    const auto slot_type = [&](std::uint32_t index) { return index == 0 ? 7 : type_of(given.objects[index]); };
    const auto object = [&](std::uint32_t index) { return slot(slot_type(index), 7 + index); };
    for (std::uint32_t index = 0; index < given.objects.size(); ++index) root.frame_types.push_back(slot_type(index));
    const auto token = static_cast<std::uint32_t>(root.frame_types.size());
    if (given.region != Transfer::Region::None) {
        root.frame_types.push_back(6);
        state(StateOp::EnterRegion, 0, {}, token);
    }
    for (std::uint32_t index = 0; index < given.objects.size(); ++index) {
        if (given.region == Transfer::Region::None || (given.region == Transfer::Region::Released && index == 0)) {
            state(StateOp::AllocateObject, given.objects[index], {}, 7 + index);
        } else {
            state(StateOp::RegionObject, given.objects[index], {slot(6, token)}, 7 + index);
        }
    }
    if (given.retained) state(StateOp::RetainObjectStorage, 0, {object(*given.retained)}, 7 + *given.retained);
    if (given.soft) state(StateOp::RegisterSoftCell, 0, {object(*given.soft)}, 7 + *given.soft);
    for (const auto& [from, field, to] : given.links) state(StateOp::WriteField, field, {object(from), object(to)});
    if (given.freed) state(StateOp::FreeObject, 0, {object(*given.freed)});
    if (given.region == Transfer::Region::Released) state(StateOp::ReleaseRegion, 0, {slot(6, token)});
    if (given.hand_over == SchedulerOp::Spawn) {
        root.blocks.push_back(scheduler(SchedulerOp::Spawn, 3, {object(0)}, 2, next()));
    } else if (given.hand_over == SchedulerOp::ParallelStart) {
        image.types.push_back({nvr::TypeKind::Signed, 64});
        const auto int64 = static_cast<std::uint32_t>(image.types.size() - 1);
        image.constants.push_back({int64, {100, 0, 0, 0, 0, 0, 0, 0}});
        const auto limit = constant(int64, static_cast<std::uint32_t>(image.constants.size() - 1));
        root.blocks.push_back(scheduler(SchedulerOp::ParallelStart, 3, {object(0), limit, limit}, 2, next()));
    } else {
        // tasks_model has no channel type: a fieldless layout names one.
        const auto channel = static_cast<std::uint32_t>(root.frame_types.size());
        image.layouts.push_back({});
        image.types.push_back({nvr::TypeKind::Object, 0, static_cast<std::uint32_t>(image.layouts.size() - 1)});
        const auto channel_type = static_cast<std::uint32_t>(image.types.size() - 1);
        root.frame_types.push_back(channel_type);
        image.types.push_back({nvr::TypeKind::Unsigned, 32});
        root.frame_types.push_back(static_cast<std::uint32_t>(image.types.size() - 1));
        state(StateOp::AllocateObject, static_cast<std::uint32_t>(image.layouts.size() - 1), {}, channel);
        image.types.push_back({nvr::TypeKind::Signed, 64});
        const auto int64 = static_cast<std::uint32_t>(image.types.size() - 1);
        image.constants.push_back({int64, {4, 0, 0, 0, 0, 0, 0, 0}});
        const auto four = static_cast<std::uint32_t>(image.constants.size() - 1);
        root.blocks.push_back(scheduler(SchedulerOp::ChannelOpen, 7, {slot(channel_type, channel), constant(int64, four)},
                                        absent, next()));
        std::vector<Value> arguments{slot(channel_type, channel), object(0)};
        if (given.hand_over == SchedulerOp::Select) {
            image.constants.push_back({root.frame_types.back(), {static_cast<std::uint8_t>(SelectArm::Send), 0, 0, 0}});
            arguments.insert(arguments.begin(), constant(root.frame_types.back(),
                                                         static_cast<std::uint32_t>(image.constants.size() - 1)));
        }
        // A select answers with the arm in a uint64, the others in a uint32.
        const auto answer = given.hand_over == SchedulerOp::Select ? 2 : channel + 1;
        root.blocks.push_back(scheduler(given.hand_over, 0, std::move(arguments), answer, next()));
    }
    root.blocks.push_back(scheduler(SchedulerOp::ScopeExit, 0, {}, absent, next()));
    root.blocks.push_back(returning(constant(2, 0)));
    Function child;
    child.parameter_count = 1;
    child.frame_types = {7};
    Exit done;
    done.kind = ExitKind::Return;
    if (given.hand_over == SchedulerOp::ParallelStart) {
        child.result_type = 2;
        done.arguments = {constant(2, 0)};
    }
    child.blocks = {step(done)};
    image.functions.push_back(child);
    if (other_release) {
        Exit release;
        release.kind = ExitKind::State;
        release.operation = StateOp::FreeObject;
        release.arguments = {slot(7, 0)};
        release.resume = 1;
        child.blocks = {step(std::move(release)), step(std::move(done))};
        image.functions.push_back(std::move(child));
    }
    return nvr::load(nvr::encode(image));
}

nvr::Type object_type(std::uint32_t layout) { return {nvr::TypeKind::Object, 0, layout}; }

} // namespace

NEURA_TEST(concurrency, transfers_trap_for_every_way_to_hide_an_unmarked_object) {
    constexpr auto list = nvr::TypeKind::List;
    struct Case {
        const char* what;
        Transfer transfer;
        nvm::TrapKind trap = nvm::TrapKind::InvalidTaskOperation;
    };
    // In each case layout 0 is marked and is the static type of the value.
    const std::vector<Case> cases{
        {"an unmarked subclass", {{object_type(0), object_type(1)}, {{absent, {2}}, {0, {2}}}, {0}, {1}, {}}},
        {"an unmarked subclass of a subclass",
         {{object_type(0), object_type(1), object_type(2)}, {{absent, {}}, {0, {}}, {1, {}}}, {0, 1}, {2}, {}}},
        {"an unmarked class behind an interface",
         {{object_type(0), object_type(1)}, {{absent, {}}, {absent, {2}, {0}}}, {0}, {1}, {}}},
        {"an unmarked class behind an interface of an interface",
         {{object_type(0), object_type(1), object_type(2)},
          {{absent, {}}, {absent, {}, {0}}, {absent, {2}, {1}}}, {0, 1}, {2}, {}}},
        {"a closure whose captures hold a list, behind a function type",
         {{object_type(0), object_type(1), {list, 0, 2}}, {{absent, {}}, {0, {9}}}, {0}, {1}, {}}},
        {"a box of a root class, in a field of the value",
         {{object_type(0), object_type(1), object_type(2)}, {{absent, {8}}, {absent, {}}, {1, {2}}}, {0, 1}, {0, 2},
          {{0, 0, 1}}}},
        {"an unmarked object three references away, past a cycle",
         {{object_type(0), object_type(1), object_type(2), object_type(3)},
          {{absent, {7, 8}}, {absent, {9}}, {absent, {2}}, {2, {2}}}, {0, 1, 2}, {0, 0, 1, 3},
          {{0, 0, 1}, {1, 0, 0}, {1, 1, 2}, {2, 0, 3}}}},
        {"a freed object behind a marked field",
         {{object_type(0), object_type(1)}, {{absent, {8}}, {absent, {2}}}, {0, 1}, {0, 1}, {{0, 0, 1}}, 1},
         nvm::TrapKind::InvalidHandle},
        {"an unmarked object of a region",
         {{object_type(0), object_type(1), object_type(2)}, {{absent, {8}}, {absent, {}}, {1, {}}}, {0, 1}, {0, 2},
          {{0, 0, 1}}, std::nullopt, SchedulerOp::Spawn, Transfer::Region::Live}},
        {"an object of a region that has ended, behind a marked field",
         {{object_type(0), object_type(1)}, {{absent, {8}}, {absent, {2}}}, {0, 1}, {0, 1}, {{0, 0, 1}}, std::nullopt,
          SchedulerOp::Spawn, Transfer::Region::Released}, nvm::TrapKind::ReleasedStorage},
        {"the retained storage of an unmarked object",
         {{object_type(0), object_type(1), object_type(2)}, {{absent, {8}}, {absent, {}}, {1, {2}}}, {0, 1}, {0, 2},
          {{0, 0, 1}}, std::nullopt, SchedulerOp::Spawn, Transfer::Region::None, 1}},
        {"an unmarked soft-pointer cell",
         {{object_type(0), object_type(1), object_type(2), {nvr::TypeKind::Bool, 1}},
          {{absent, {8}}, {absent, {7, 10, 10}}, {1, {7, 10, 10}}}, {0, 1}, {0, 2}, {{0, 0, 1}}, std::nullopt,
          SchedulerOp::Spawn, Transfer::Region::None, std::nullopt, 1}},
    };
    for (const auto& [what, given, trap] : cases) {
        for (const auto hand_over : {SchedulerOp::Spawn, SchedulerOp::ChannelSend, SchedulerOp::ChannelTrySend,
                                     SchedulerOp::Select, SchedulerOp::ParallelStart}) {
            auto transfer = given;
            transfer.hand_over = hand_over;
            const auto actual = run_captured(transfer_image(transfer)).result;
            const auto searched = run_captured(transfer_image(transfer, true)).result;
            check(actual.trap.kind == trap, std::string(what) + " traps at " +
                      std::string(scheduler_op_names[static_cast<std::size_t>(hand_over)]) + ", not: " +
                      std::to_string(static_cast<int>(actual.trap.kind)) + " " + actual.trap.detail);
            check(actual.trap.kind == searched.trap.kind && actual.trap.detail == searched.trap.detail &&
                      actual.trap.function == searched.trap.function && actual.trap.block == searched.trap.block &&
                      actual.steps == searched.steps,
                  std::string(what) + " traps where the full search does");
        }
    }
}

NEURA_TEST(concurrency, only_types_that_reach_no_unmarked_layout_are_proven) {
    const auto proven = [](const Transfer& given) {
        const auto result = nvr::proven_transfers(transfer_image(given));
        return std::string(result.begin(), result.end());
    };
    const auto flags = [](std::initializer_list<int> values) { return std::string(values.begin(), values.end()); };
    const std::vector<nvr::Type> two{object_type(0), object_type(1)};
    const std::vector<nvr::Type> three{object_type(0), object_type(1), object_type(2)};
    check(proven({two, {{absent, {2, 3, 7, 8}}, {absent, {7}}}, {0, 1}, {0}, {}}) == flags({1, 1}),
          "marked layouts that hold each other, scalars and text");
    check(proven({two, {{absent, {}}, {0, {7}}}, {0, 1}, {0}, {}}) == flags({1, 1}), "a marked subclass");
    check(proven({two, {{absent, {}}, {0, {}}}, {0}, {0}, {}}) == flags({0, 0}), "an unmarked subclass");
    check(proven({three, {{absent, {}}, {0, {}}, {0, {}}}, {0, 1}, {0}, {}}) == flags({0, 1, 0}),
          "a sibling of an unmarked subclass stays proven");
    check(proven({three, {{absent, {8}}, {absent, {}}, {absent, {}, {1}}}, {0, 1}, {0}, {}}) == flags({0, 0, 0}),
          "a field whose interface has an unmarked class");
    check(proven({{object_type(0), object_type(1), object_type(2), object_type(3)},
                  {{absent, {}}, {0, {9}}, {absent, {}}, {2, {}}}, {0, 1, 2}, {0}, {}}) == flags({0, 0, 0, 0}),
          "a field of a subclass counts for its parent");
    check(proven({{object_type(0), object_type(1), object_type(2), object_type(3)},
                  {{absent, {9}}, {absent, {9}}, {absent, {}}, {2, {}}}, {0, 1, 2}, {0}, {}}) == flags({0, 0, 0, 0}),
          "every class with a field of the type counts");
    check(proven({{object_type(0), object_type(1), object_type(2), object_type(3)},
                  {{absent, {}}, {0, {}}, {1, {}}, {1, {}}}, {0, 1}, {0}, {}}) == flags({0, 0, 0, 0}),
          "two unmarked classes with the same ancestors");
    // Layout 2 has the interfaces 0 and 1, and each of them extends another,
    // 3 and 4, which are the types of the fields of 5 and 6.
    check(proven({{object_type(0), object_type(1), object_type(2), object_type(3), object_type(4), object_type(5),
                   object_type(6)},
                  {{absent, {}, {3}}, {absent, {}, {4}}, {absent, {}, {0, 1}}, {absent, {}}, {absent, {}},
                   {absent, {10}}, {absent, {11}}}, {0, 1, 3, 4, 5, 6}, {0}, {}}) == flags({0, 0, 0, 0, 0, 0, 0}),
          "every interface of an unmarked class, and what each extends");

    // Operations after which a reference may be stale, nil, or a Cell's.
    auto image = transfer_image({two, {{absent, {2}}, {absent, {7}}}, {0, 1}, {0}, {}});
    check(nvr::proven_transfers(image) == std::vector<char>{1, 1}, "the image without such an operation");
    auto& operation = image.functions.front().blocks[1].exits.front();
    check(operation.kind == ExitKind::State, "the block allocates");
    for (const auto released : {StateOp::FreeObject, StateOp::EnterRegion, StateOp::ReleaseRegion,
                                StateOp::RegionObject, StateOp::RegionCollection, StateOp::RegionRepeat,
                                StateOp::MoveToRegion, StateOp::RetainCellStorage, StateOp::RetainObjectStorage,
                                StateOp::RegisterSoftCell}) {
        operation.operation = released;
        check(nvr::proven_transfers(image) == std::vector<char>{0, 0}, "nothing is proven in an image that uses it");
    }
    operation.operation = StateOp::WriteField;
    check(nvr::proven_transfers(image) == std::vector<char>{1, 1}, "an ordinary operation keeps the proof");
    // The loader refuses a marked layout that holds a collection; the proof
    // does not rely on it.
    auto holder = image;
    holder.types.push_back({nvr::TypeKind::List, 0, 2});
    holder.layouts[0].fields[0] = static_cast<std::uint32_t>(holder.types.size() - 1);
    check(nvr::proven_transfers(holder) == std::vector<char>{0, 0}, "a marked layout that holds a list");
    image.transferable_layouts.reset();
    check(nvr::proven_transfers(image) == std::vector<char>{0, 0}, "nor in one without tasks");
}

NEURA_TEST(concurrency, nested_scope_chain_parks_until_the_task_limit) {
    std::ifstream file(backend_dir(environment) / "task-chain.nvra");
    const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    const auto image = nvr::load(nvr::encode(decompiler::assemble(text)));
    nvm::RunLimits limits;
    limits.max_tasks = 1024;
    const auto first = run_captured(image, limits);
    check(first.result.trap.kind == nvm::TrapKind::TaskLimit, "the chain ends at the task limit");
    check_equal(nvm::exit_status(first.result.trap), 137, "task limit status");
    // Each of the 1,023 spawned tasks holds a 20-cell record, a 1-cell scope, and a one-slot frame
    // (2 cells): 23 cells. The root holds no spawned record; it is charged 4 cells like a task
    // under the first accounting plus one more slot: 5 cells.
    check_equal(first.result.peak_heap_cells, std::uint64_t{23 * 1023 + 5}, "parked tasks are charged as heap cells");
    check_equal(first.result.steps, std::uint64_t{3 * 1024 - 1}, "three scheduler steps per task");
    const auto& detail = first.result.trap.detail;
    check(detail.find("task 1023 spawned at function 1 block 1 by task 1022") != std::string::npos &&
          detail.find("by task 1019 ... 1015 more spawns ... spawned at function 1 block 1 by task 3") !=
              std::string::npos &&
          detail.find("spawned at function 0 block 1 by task 0)") != std::string::npos,
          "the trap names the trapping task and both ends of its spawn chain");
    check(detail.size() < 1024, "a deep spawn chain is abbreviated");
    check_same_run(run_captured(image, limits).result, first.result, "repeat from clean state");
}

NEURA_TEST(concurrency, scope_and_handle_rules_are_checked_at_run_time) {
    const auto expect_invalid = [](const Image& fixture, std::string_view text, std::string_view output) {
        const auto run = run_captured(nvr::load(nvr::encode(fixture)));
        check(run.result.trap.kind == nvm::TrapKind::InvalidTaskOperation &&
              run.result.trap.detail.find(text) != std::string::npos, std::string(text));
        check_equal(run.output, std::string(output), std::string(text) + ": output before the fault");
    };
    Exit skip;
    skip.resume = 1;
    auto unscoped = tasks_model();
    unscoped.functions[0].blocks[0] = step(skip);
    expect_invalid(unscoped, "no enclosing scope in the current function", "");

    auto open = tasks_model();
    skip.resume = 8;
    open.functions[0].blocks[7] = step(skip);
    expect_invalid(open, "return leaves an open scope", "R1\nA1\nA2\nB\nR2\n");

    auto forged = tasks_model();
    forged.constants.push_back({6, {9, 0, 0, 0, 0, 0, 0, 0}});
    forged.functions[0].blocks[5] = scheduler(SchedulerOp::Join, 0, {constant(6, 7)}, 4, 6);
    expect_invalid(forged, "task handle is outside its owning scope", "R1\n");

    auto stale = tasks_model();
    stale.functions[0].blocks[8] = scheduler(SchedulerOp::IsFinished, 0, {slot(6, 2)}, 6, 9);
    expect_invalid(stale, "task handle is outside its owning scope", "R1\nA1\nA2\nB\n");
}

NEURA_TEST(concurrency, zero_quantum_is_rejected_before_the_run_starts) {
    nvm::RunLimits limits;
    limits.task_quantum = 0;
    const auto image = nvr::load(nvr::encode(tasks_model()));
    try {
        nvm::Execution execution(image, {}, limits);
        fail("a concurrent execution accepted a zero quantum");
    } catch (const std::invalid_argument&) {
    }
    const auto serial = nvr::load(nvr::encode(hello_model()));
    check_equal(run_captured(serial, limits).result.status, 0, "a serial image ignores the quantum");
}

NEURA_TEST(concurrency, task_dump_and_run_wide_termination) {
    auto fixture = tasks_model();
    fixture.imports.push_back({"neura.process.exit", 1, {2}, 0, 5});
    auto& exit = fixture.functions[1].blocks[0].exits.front();
    exit.target = 1;
    exit.arguments = {constant(2, 1)};
    const auto image = nvr::load(nvr::encode(fixture));
    nvm::Execution execution(image, {});
    check(execution.advance().kind == nvm::Event::Kind::HostRequest, "root reaches its first request");
    const auto root_dump = execution.dump_tasks();
    check(root_dump.find("task 0  root  parked: host request 0\n") != std::string::npos &&
          root_dump.find("\n  task 2  spawned at function 0 block 2  runnable\n") != std::string::npos,
          "the dump lists runnable children under their parent");
    const auto json = execution.dump_tasks(nvm::TaskDumpFormat::Json);
    check(json.starts_with("{\"tasks\":[{\"id\":0,\"parent\":null,\"spawned_at\":null,") &&
          json.find("{\"id\":2,\"parent\":0,\"spawned_at\":\"function 0 block 2\",\"state\":\"runnable\"") !=
              std::string::npos && json.ends_with("]}\n"),
          "the JSON dump carries the same tasks");
    execution.complete(nvm::HostCompletion::ok());
    check(execution.advance().kind == nvm::Event::Kind::HostRequest, "child reaches its first request");
    check(execution.dump_tasks().find("task 0  root  parked: join of task 1\n") != std::string::npos,
          "the dump names the task a join waits for");
    execution.complete(nvm::HostCompletion::terminate(7));
    const auto end = execution.advance();
    check(end.kind == nvm::Event::Kind::Completed && end.status == 7, "child exit terminates the run");

    fixture.functions[1].blocks[0] = trapping();
    fixture.imports.pop_back();
    const auto trap = run_captured(nvr::load(nvr::encode(fixture)));
    check_equal(trap.output, std::string("R1\n"), "child trap ends the run before any sibling effect");
    check(trap.result.trap.kind == nvm::TrapKind::Program &&
          trap.result.trap.detail.find("task 1 spawned at function 0 block 1 by task 0") != std::string::npos,
          "child trap reports the spawn site");
}

NEURA_TEST(concurrency, collection_preserves_parked_frames_and_finished_results) {
    auto fixture = tasks_model();
    fixture.constants.push_back({6, {0, 0, 0, 0, 0, 0, 0, 0}});
    fixture.constants.push_back({6, {1, 0, 0, 0, 0, 0, 0, 0}});
    const auto slice = [](std::uint32_t result, std::uint32_t resume, std::uint32_t text) {
        Exit exit;
        exit.kind = ExitKind::State;
        exit.operation = StateOp::TextSlice;
        exit.arguments = {constant(3, text), constant(6, 7), constant(6, 8)};
        exit.result_slot = result;
        exit.resume = resume;
        return step(std::move(exit));
    };
    auto& root = fixture.functions[0];
    root.frame_types.insert(root.frame_types.end(), {3, 3});
    root.blocks[3] = slice(7, 5, 2);
    root.blocks[5] = scheduler(SchedulerOp::Join, 0, {slot(6, 3)}, 4, 6);
    root.blocks[6] = scheduler(SchedulerOp::Join, 0, {slot(6, 2)}, 8, 7);
    root.blocks[8] = console(slot(3, 7), 1, 11, 10);
    root.blocks[9] = returning(slot(2, 4));
    root.blocks.push_back(console(slot(3, 8), 1, 9, 10));
    auto& a = fixture.functions[1];
    a.frame_types = {3};
    a.result_type = 3;
    a.blocks = {slice(0, 1, 4), returning(slot(3, 0))};
    auto& b = fixture.functions[2];
    b.frame_types = {3};
    b.blocks.clear();
    for (std::uint32_t i = 0; i < 40; ++i) b.blocks.push_back(slice(0, i + 1, 6));
    b.blocks.push_back(returning(constant(2, 0)));
    const auto image = nvr::load(nvr::encode(fixture));

    nvm::RunLimits limits;
    // 45 cells of program data, plus 19 more for each of the two task records than one cell.
    limits.max_heap_cells = 45 + 2 * 19;
    const auto bounded = run_captured(image, limits);
    check_equal(bounded.result.status, 0, "collection allows more allocations than fit at once");
    check_equal(bounded.output, std::string("R\nA\n"), "parked frame and unjoined child result survive collection");
    check(run_captured(image).result.peak_heap_cells > limits.max_heap_cells, "fixture exceeds the bound without collection");
}

NEURA_TEST(concurrency, scheduler_exits_through_fleet) {
    const auto image = nvr::load(nvr::encode(tasks_model()));
    nvm::RunLimits limits;
    limits.task_quantum = 1;
    limits.profile = true;
    const auto serial = capture_serial_members(image, limits);
    for (const auto window : {1U, 3U, 4096U}) {
        nvm::ModelDevice model(image);
        nvm::VerifyingDevice verifying(model);
        const auto cpu = check_corpus_fleet(image, limits, nullptr, window, serial, "reference scheduler fleet");
        const auto gpu = check_corpus_fleet(image, limits, &verifying, window, serial, "model scheduler fleet");
        check(cpu == gpu, "scheduler fleet uses equal rounds with and without a device");
        check(model.statistics().evaluated > 0, "model evaluated scheduler blocks");
    }
}

NEURA_TEST(concurrency, task_images_use_the_concurrent_trace_version_and_serial_images_reject_it) {
    // An image with tasks records the concurrent trace (version 3) even when
    // it makes no request.
    auto fixture = tasks_model();
    const auto image = nvr::load(nvr::encode(fixture));
    CapturingConsole console;
    nvm::HostRegistry registry;
    registry.add(console);
    const auto recorded = nvm::record(image, nvm::bind(image, registry), {});
    check(recorded.settings.has_value(), "a task image records its settings");
    check(nvm::write_trace(recorded).starts_with("neura-trace 3\nsettings quantum 1024 "), "version 3");
    // A serial image refuses a trace of an image with tasks.
    const auto serial = nvr::load(nvr::encode(hello_model()));
    const auto replayed = nvm::replay(serial, recorded, {});
    check(!replayed.matches && replayed.difference.find("image with tasks") != std::string::npos,
          "a serial image does not replay a concurrent trace: " + replayed.difference);
}

} // namespace neura::testing
