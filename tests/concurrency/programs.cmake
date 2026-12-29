# End-to-end evidence for scoped tasks (docs/lang/Concurrency.md, phase 1):
# each fixture under programs/ is built from source with and without
# optimization and through a .nir file, and every build must give the same
# output and status under each quantum, run after run. The default quantum
# is compared with the recorded <name>.expected. Then the image-level tools are
# checked on the same images without their sources.
if(NOT DEFINED NEURA OR NOT DEFINED SOURCE_DIR OR NOT DEFINED TEST_DIR)
    message(FATAL_ERROR "Provide NEURA, SOURCE_DIR, and TEST_DIR")
endif()

file(REMOVE_RECURSE "${TEST_DIR}")
file(MAKE_DIRECTORY "${TEST_DIR}")
set(programs "${SOURCE_DIR}/tests/concurrency/programs")

# Runs ask for the automatic choice of the collector, which for a program with
# tasks depends on its native programs. Each fixture also runs with none named.
set(collector --gc=auto)
function(neura prefix)
    set(command ${ARGN})
    if("${ARGV1}" MATCHES "^(run|test)$" AND collector)
        list(INSERT command 1 ${collector})
    endif()
    execute_process(
        COMMAND "${NEURA}" ${command}
        WORKING_DIRECTORY "${TEST_DIR}"
        RESULT_VARIABLE status
        OUTPUT_VARIABLE stdout
        ERROR_VARIABLE stderr
    )
    set("${prefix}_status" "${status}" PARENT_SCOPE)
    set("${prefix}_stdout" "${stdout}" PARENT_SCOPE)
    set("${prefix}_stderr" "${stderr}" PARENT_SCOPE)
endfunction()

function(must label)
    neura(result ${ARGN})
    if(NOT result_status STREQUAL "0")
        message(FATAL_ERROR "${label}: ${ARGN} failed with status ${result_status}\n${result_stderr}")
    endif()
    set(must_stdout "${result_stdout}" PARENT_SCOPE)
    set(must_stderr "${result_stderr}" PARENT_SCOPE)
endfunction()

function(same_bytes label left right)
    execute_process(COMMAND "${CMAKE_COMMAND}" -E compare_files "${TEST_DIR}/${left}" "${TEST_DIR}/${right}"
        RESULT_VARIABLE different)
    if(NOT different STREQUAL "0")
        message(FATAL_ERROR "${label}: ${left} and ${right} differ")
    endif()
endfunction()

# name, expected status, and a pattern the standard error of a run must match
# (empty: standard error must be empty). Extra arguments are run options.
set(fixtures fan-out values join-wait continuation-handoff detached child-trap child-exit task-limit
    channel-order backpressure select-rotation cancellation tasks-helpers worker-group
    collect-parked queued-limit deadlock deadline spawn-sites select-timer-default select-request-timer
    started-requests select-wait-generation linked-work)
set(status_select-wait-generation 0)
set(status_linked-work 0)
set(status_fan-out 0)
set(status_values 0)
set(status_join-wait 0)
set(status_continuation-handoff 0)
set(options_continuation-handoff --max-heap-cells 1024)
set(status_detached 0)
set(status_child-trap 136)
set(stderr_child-trap "child-trap.nvr: trap: source arithmetic failure \\(trap reason 1\\): \\(task 2 spawned at child-trap.nra:10:21 by task 1 spawned at child-trap.nra:18:24 by task 0\\) in function [0-9]+ block [0-9]+ at child-trap.nra:6:52\n$")
set(status_child-exit 7)
set(status_task-limit 0)
foreach(phase2 IN ITEMS channel-order backpressure select-rotation cancellation tasks-helpers worker-group
        collect-parked queued-limit deadline spawn-sites select-timer-default select-request-timer
        started-requests)
    set(status_${phase2} 0)
endforeach()
# A deadlock ends the run with status 134 (Abort), the diagnostic, the wait chain, and a task dump (10.5).
set(status_deadlock 134)
set(stderr_deadlock "^[^\n]*deadlock.nvr: trap: deadlock: all tasks are parked\nwait chain: task 0 \\(parked: join of task 1\\) -> task 1 \\(parked: receive on channel 1 \\(0 of 0 queued, 0 senders waiting\\)\\)\ntask 0  root  parked: join of task 1\n")
# Timers and deadlines read the monotonic clock; the output never contains a duration.
set(options_deadline --allow-clock)
# Virtual time makes the ticks before a select's timer arm fires exact.
set(options_select-timer-default --allow-clock --virtual-time)
# Started host requests (Std.Concurrent.Pending) on virtual time.
set(options_select-request-timer --allow-clock --virtual-time)
set(options_started-requests --allow-clock --virtual-time)

file(GLOB found "${programs}/*.nra")
list(LENGTH found found_count)
list(LENGTH fixtures fixture_count)
if(NOT found_count EQUAL fixture_count)
    message(FATAL_ERROR "programs/ holds ${found_count} fixtures but ${fixture_count} are listed")
endif()

set(quanta 1 2 3 7 64 1024)
set(compared 0)
foreach(name IN LISTS fixtures)
    set(source "${programs}/${name}.nra")
    file(READ "${programs}/${name}.expected" expected)
    must("${name}" build "${source}" -o "${name}.nvr")
    must("${name}" build --no-optimize "${source}" -o "${name}.unoptimized.nvr")
    must("${name}" emit-ir "${source}" -o "${name}.nir")
    must("${name}" build "${name}.nir" -o "${name}.from-nir.nvr")
    same_bytes("${name}: source and .nir routes" "${name}.nvr" "${name}.from-nir.nvr")
    must("${name}" build "${source}" -o "${name}.again.nvr")
    same_bytes("${name}: repeated build" "${name}.nvr" "${name}.again.nvr")

    # These golden outputs and repeated schedules require the FIFO oracle.
    neura(run run --scheduler=reference ${options_${name}} "${name}.nvr")
    if(NOT run_status STREQUAL "${status_${name}}" OR NOT run_stdout STREQUAL "${expected}")
        message(FATAL_ERROR "${name}: expected status ${status_${name}} and the recorded output, got ${run_status}\n${run_stdout}\n${run_stderr}")
    endif()
    if(DEFINED stderr_${name})
        if(NOT run_stderr MATCHES "${stderr_${name}}")
            message(FATAL_ERROR "${name}: unexpected diagnostic\n${run_stderr}")
        endif()
    elseif(NOT run_stderr STREQUAL "")
        message(FATAL_ERROR "${name}: unexpected standard error\n${run_stderr}")
    endif()

    # Optimized and unoptimized builds agree under every quantum, and a
    # repeated run from clean state reproduces each of them, statistics
    # included.
    set(distinct "")
    foreach(quantum IN LISTS quanta)
        neura(optimized run --scheduler=reference --stats ${options_${name}} --task-quantum ${quantum} "${name}.nvr")
        neura(repeated run --scheduler=reference --stats ${options_${name}} --task-quantum ${quantum} "${name}.nvr")
        neura(unoptimized run --scheduler=reference ${options_${name}} --task-quantum ${quantum} "${name}.unoptimized.nvr")
        if(NOT optimized_status STREQUAL "${status_${name}}")
            message(FATAL_ERROR "${name}, quantum ${quantum}: status ${optimized_status}\n${optimized_stderr}")
        endif()
        if(NOT repeated_status STREQUAL optimized_status OR NOT repeated_stdout STREQUAL optimized_stdout OR
           NOT repeated_stderr STREQUAL optimized_stderr)
            message(FATAL_ERROR "${name}, quantum ${quantum}: a repeated run differs\n${optimized_stderr}\n${repeated_stderr}")
        endif()
        set(collector)
        neura(unflagged run --scheduler=reference --stats ${options_${name}} --task-quantum ${quantum} "${name}.nvr")
        set(collector --gc=auto)
        if(NOT unflagged_status STREQUAL optimized_status OR NOT unflagged_stdout STREQUAL optimized_stdout OR
           NOT unflagged_stderr STREQUAL optimized_stderr)
            message(FATAL_ERROR "${name}, quantum ${quantum}: --gc=auto changes the run\n${unflagged_stderr}\n${optimized_stderr}")
        endif()
        if(NOT unoptimized_status STREQUAL optimized_status OR NOT unoptimized_stdout STREQUAL optimized_stdout)
            message(FATAL_ERROR "${name}, quantum ${quantum}: optimized and unoptimized builds differ\n${optimized_stdout}\n--\n${unoptimized_stdout}")
        endif()
        if(NOT optimized_stderr MATCHES "peak tasks [1-9]")
            message(FATAL_ERROR "${name}: --stats does not report peak tasks\n${optimized_stderr}")
        endif()
        string(SHA256 digest "${optimized_stdout}")
        list(APPEND distinct "${digest}")
        math(EXPR compared "${compared} + 1")
    endforeach()
    list(REMOVE_DUPLICATES distinct)
    list(LENGTH distinct schedules_${name})

    # The image without its sources: lossless assembly, and decompilation
    # of a build that carries neither a source map nor names.
    must("${name}" disassemble "${name}.nvr" -o "${name}.nvra")
    must("${name}" assemble "${name}.nvra" -o "${name}.reassembled.nvr")
    same_bytes("${name}: assembly round trip" "${name}.nvr" "${name}.reassembled.nvr")
    file(READ "${TEST_DIR}/${name}.nvra" assembly)
    # A task image is 1.5, or 1.7 when a function returns several result words (a tuple, or an
    # ExitCode, which every program's main returns), or 1.9 when it holds a concat-text state operation:
    # since the 0.3.0 modernization the standard library builds its messages with string chains
    # (Std.Core.Error.message and io_text), which every program that reports an error links. A program
    # that starts a host request needs 1.14 and is written as 1.18, the newest minor (docs/runtime/NVR.md,
    # Released versions).
    if(NOT assembly MATCHES "\nnvr 1\\.([579]|18) profile 1\n" OR NOT assembly MATCHES "exit scheduler scope-enter" OR
       NOT assembly MATCHES "exit scheduler spawn" OR NOT assembly MATCHES "transferable-layouts \\[")
        message(FATAL_ERROR "${name}: the assembly does not show a 1.5 task image")
    endif()
    must("${name}" build --no-source-map "${source}" -o "${name}.bare.nvr")
    must("${name}" decompile "${name}.bare.nvr")
    if(NOT must_stdout MATCHES "scope-enter \\[decoded\\] \\[reconstructed: scope " OR
       NOT must_stdout MATCHES "spawn f[0-9]+\\([^)]*\\) \\[decoded\\]")
        message(FATAL_ERROR "${name}: decompilation does not label scheduler operations\n${must_stdout}")
    endif()
    if(must_stdout MATCHES "scope pair unresolved")
        message(FATAL_ERROR "${name}: the compiler's own scopes were not paired\n${must_stdout}")
    endif()
endforeach()

# The quantum changes the interleaving of these fixtures, so the comparison
# above is not between runs that happen to be identical.
if(schedules_fan-out LESS 3)
    message(FATAL_ERROR "fan-out printed ${schedules_fan-out} distinct outputs across quanta; expected at least 3")
endif()

# Polls ride on call and back-edge exits of a program that spawns.
file(READ "${TEST_DIR}/fan-out.nvra" assembly)
if(NOT assembly MATCHES "exit call poll" OR NOT assembly MATCHES "exit continue poll")
    message(FATAL_ERROR "fan-out carries no polls on calls and back edges")
endif()
# A handle that is discarded gives a spawn without a result slot.
file(READ "${TEST_DIR}/detached.nvra" assembly)
if(NOT assembly MATCHES "exit scheduler spawn target [0-9]+ arguments \\[ [^]]* \\] result - ")
    message(FATAL_ERROR "detached does not spawn without a result slot")
endif()

# A program without tasks carries no poll and no 1.5 feature.
must("hello" build "${SOURCE_DIR}/examples/hello-world/hello-world.nra" -o hello.nvr)
must("hello" disassemble hello.nvr)
if(must_stdout MATCHES " poll " OR must_stdout MATCHES "transferable-layouts" OR must_stdout MATCHES "\nnvr 1\\.5 ")
    message(FATAL_ERROR "a program without tasks was built as a task image")
endif()

# Tasks whose handle is discarded do not accumulate: 20,000 of them fit in
# a heap far smaller than their records would need together (20 cells each).
# The loop polls once per iteration, so the root starts 1,024 tasks in each
# turn: at most those and the root are live.
neura(bounded run --stats --max-heap-cells 60000 detached.nvr)
if(NOT bounded_status STREQUAL "0" OR NOT bounded_stderr MATCHES "peak tasks 1025, peak queued messages 0, peak pending requests 0\n")
    message(FATAL_ERROR "detached: expected the tasks of one quantum to be live at most\n${bounded_stderr}")
endif()

# ---------------------------------------------------------------------------
# Phase 2 and 3 evidence beyond the shared matrix above.

# A full buffer parks its senders: the buffer never held more than its capacity (2), though three producers
# and a slow consumer ran. The fixture's own output shows the producers waiting.
neura(pressure run --stats backpressure.nvr)
if(NOT pressure_status STREQUAL "0" OR NOT pressure_stderr MATCHES "peak queued messages 2,")
    message(FATAL_ERROR "backpressure: the buffer was not bounded by its capacity\n${pressure_stderr}")
endif()
file(READ "${programs}/backpressure.expected" pressure_expected)
string(REGEX MATCH "slow consumer: ([0-9]+) of 18 sends waited" slow_line "${pressure_expected}")
set(slow_waits "${CMAKE_MATCH_1}")
string(REGEX MATCH "fast consumer: ([0-9]+) of 18 sends waited" fast_line "${pressure_expected}")
set(fast_waits "${CMAKE_MATCH_1}")
if(slow_line STREQUAL "" OR fast_line STREQUAL "" OR NOT slow_waits GREATER fast_waits OR NOT fast_waits GREATER 0)
    message(FATAL_ERROR "backpressure: a slow consumer should make more sends wait (${slow_waits}) than a fast one (${fast_waits})")
endif()

# Collection with parked tasks and buffered messages. 120 parked senders cost about 8,000 live cells, so the
# limit leaves little room: only a collector that keeps parked frames, held values, and buffered messages as roots
# and reclaims the garbage can finish. The unlimited run's peak is larger, and the output is the same.
neura(unlimited run --stats collect-parked.nvr)
neura(limited run --stats --max-heap-cells 9500 collect-parked.nvr)
file(READ "${programs}/collect-parked.expected" collect_expected)
if(NOT unlimited_status STREQUAL "0" OR NOT limited_status STREQUAL "0" OR
   NOT unlimited_stdout STREQUAL "${collect_expected}" OR NOT limited_stdout STREQUAL "${collect_expected}")
    message(FATAL_ERROR "collect-parked: expected the same complete output with and without a heap limit\n"
                        "${unlimited_stderr}\n${limited_stdout}\n${limited_stderr}")
endif()
string(REGEX MATCH "peak heap cells ([0-9]+)," unlimited_peak_text "${unlimited_stderr}")
set(unlimited_peak "${CMAKE_MATCH_1}")
string(REGEX MATCH "peak heap cells ([0-9]+)," limited_peak_text "${limited_stderr}")
set(limited_peak "${CMAKE_MATCH_1}")
if(unlimited_peak STREQUAL "" OR limited_peak STREQUAL "" OR NOT limited_peak LESS_EQUAL 9500 OR
   NOT unlimited_peak GREATER 9500)
    message(FATAL_ERROR "collect-parked: expected a peak of at most 9500 cells under the limit and more without it, "
                        "got ${limited_peak} and ${unlimited_peak}")
endif()
if(NOT limited_stderr MATCHES "peak tasks 121,")
    message(FATAL_ERROR "collect-parked: the senders were not all parked at once\n${limited_stderr}")
endif()
# A limit below the live data still traps, at the allocation that does not fit.
neura(starved run --max-heap-cells 5000 collect-parked.nvr)
if(starved_status STREQUAL "0" OR NOT starved_stderr MATCHES "trap: heap limit exceeded")
    message(FATAL_ERROR "collect-parked: a heap limit below the live data did not trap\n${starved_stderr}")
endif()

# --max-queued-messages: the ninth buffered value traps with status 137 at the send that would exceed the limit,
# naming the task that sent it; a limit equal to the peak (12) lets the run finish.
neura(queued run --max-queued-messages 8 queued-limit.nvr)
if(NOT queued_status STREQUAL "137" OR
   NOT queued_stdout MATCHES "second channel holds 2, 8 buffered in all\n$" OR queued_stdout MATCHES "second channel holds 3" OR
   NOT queued_stderr MATCHES "trap: queued message limit exceeded: buffering another message \\(task 1 spawned at queued-limit.nra:25:13 by task 0\\)")
    message(FATAL_ERROR "queued-limit: expected status 137 after eight buffered values\n${queued_status}\n${queued_stdout}\n${queued_stderr}")
endif()
neura(queued_enough run --max-queued-messages 12 queued-limit.nvr)
file(READ "${programs}/queued-limit.expected" queued_expected)
if(NOT queued_enough_status STREQUAL "0" OR NOT queued_enough_stdout STREQUAL "${queued_expected}")
    message(FATAL_ERROR "queued-limit: a limit equal to the peak should not trap\n${queued_enough_stderr}")
endif()

# Deadlock: the message, the wait chain, and the dump of every task, at status 134 (Abort).
neura(deadlocked run deadlock.nvr)
foreach(line IN ITEMS
        "trap: deadlock: all tasks are parked\n"
        "wait chain: task 0 \\(parked: join of task 1\\) -> task 1 \\(parked: receive on channel 1 "
        "\n  task 1  spawned at deadlock.nra:26:23  parked: receive on channel 1 \\(0 of 0 queued, 0 senders waiting\\)\n"
        "\n  task 2  spawned at deadlock.nra:27:23  parked: receive on channel 2 \\(0 of 0 queued, 0 senders waiting\\)\n"
        "\n      wait_for at deadlock.nra:11:12\n")
    if(NOT deadlocked_stderr MATCHES "${line}")
        message(FATAL_ERROR "deadlock: the diagnostic lacks '${line}'\n${deadlocked_stderr}")
    endif()
endforeach()
if(NOT deadlocked_status STREQUAL "134" OR NOT deadlocked_stdout STREQUAL "before the deadlock\nroot joins one\none waits\ntwo waits\n")
    message(FATAL_ERROR "deadlock: expected status 134 and the output printed before it\n${deadlocked_status}\n${deadlocked_stdout}")
endif()

# Plain join parks once on the chosen child (not its sibling), then
# repeated joins of a finished child are immediate. A void join still
# produces a wake at the child's finish boundary.
must("record plain joins" run --trace-events join-wait.events --record join-wait.trace join-wait.nvr)
file(STRINGS "${TEST_DIR}/join-wait.events" join_events REGEX "\"event\":\"(park|finish|wake)\"")
set(join_order "")
foreach(line IN LISTS join_events)
    string(JSON event GET "${line}" event)
    string(JSON task GET "${line}" task)
    string(APPEND join_order "${event}:${task};")
endforeach()
if(NOT join_order STREQUAL "park:0;finish:1;finish:2;wake:0;park:0;finish:3;wake:0;")
    message(FATAL_ERROR "plain join ownership/wake sequence differs: ${join_order}")
endif()
neura(join_replay run --deny-all --replay join-wait.trace join-wait.nvr)
file(READ "${programs}/join-wait.expected" join_expected)
if(NOT join_replay_status STREQUAL "0" OR NOT join_replay_stdout STREQUAL join_expected)
    message(FATAL_ERROR "plain join replay differs: ${join_replay_status}\n${join_replay_stdout}\n${join_replay_stderr}")
endif()

# Exercise duplicate losing arms, a new select of the same object, and
# cancellation after two earlier committed selections. There must be exactly
# one wake of the worker for each parked select.
must("record select generations" run --trace-events select-generations.events --record select-generations.trace
     select-wait-generation.nvr)
file(STRINGS "${TEST_DIR}/select-generations.events" select_parks REGEX "\"event\":\"park\".*\"task\":1,\"reason\":\"select")
file(STRINGS "${TEST_DIR}/select-generations.events" select_wakes REGEX "\"event\":\"wake\".*\"task\":1")
list(LENGTH select_parks select_park_count)
list(LENGTH select_wakes select_wake_count)
if(NOT select_park_count EQUAL 3 OR NOT select_wake_count EQUAL 3)
    message(FATAL_ERROR "reference select generations: ${select_park_count} parks, ${select_wake_count} wakes")
endif()
must("replay select generations" run --deny-all --replay select-generations.trace select-wait-generation.nvr)
file(READ "${programs}/select-wait-generation.expected" select_generation_expected)
if(NOT must_stdout STREQUAL select_generation_expected)
    message(FATAL_ERROR "reference select generation replay differs: ${must_stdout}")
endif()
neura(select_limit run --max-queued-messages 1 --trace-events select-limit.events select-wait-generation.nvr -- limit)
if(NOT select_limit_status STREQUAL "137" OR NOT select_limit_stdout STREQUAL "" OR
   NOT select_limit_stderr MATCHES "queued message limit exceeded: buffering another message")
    message(FATAL_ERROR "reference select send limit: ${select_limit_status}\n${select_limit_stdout}\n${select_limit_stderr}")
endif()
file(STRINGS "${TEST_DIR}/select-limit.events" select_limit_sends REGEX "\"event\":\"send\"")
list(LENGTH select_limit_sends select_limit_sent)
if(NOT select_limit_sent EQUAL 1)
    message(FATAL_ERROR "reference select committed a send before resource reservation")
endif()

# Trace events (14.2): one JSON line per scheduler event. The counts follow from the program: spawn-sites spawns
# eight tasks (five at one site, one each at three others), each starts once and finishes once, and the seven values
# sent are the seven received. Two runs give identical files, and --trace-wall-time adds the only field that
# differs.
neura(first_trace run --trace-events trace-a.jsonl spawn-sites.nvr)
neura(second_trace run --trace-events trace-b.jsonl spawn-sites.nvr)
same_bytes("trace events of two runs" trace-a.jsonl trace-b.jsonl)
file(READ "${TEST_DIR}/trace-a.jsonl" trace)
string(REGEX MATCHALL "[^\n]+" trace_lines "${trace}")
foreach(event IN ITEMS spawn start finish send receive park wake)
    set(count_${event} 0)
endforeach()
set(spawned "")
set(started "")
set(finished "")
set(sites "")
foreach(line IN LISTS trace_lines)
    string(JSON event ERROR_VARIABLE invalid GET "${line}" event)
    if(NOT invalid STREQUAL "NOTFOUND")
        message(FATAL_ERROR "trace events: not a JSON line with an event: ${line}\n${invalid}")
    endif()
    string(JSON tick GET "${line}" tick)
    string(JSON task GET "${line}" task)
    if(NOT DEFINED count_${event})
        set(count_${event} 0)
    endif()
    math(EXPR count_${event} "${count_${event}} + 1" OUTPUT_FORMAT DECIMAL)
    if(event STREQUAL "spawn")
        string(JSON child GET "${line}" child)
        string(JSON site GET "${line}" at)
        list(APPEND spawned "${child}")
        list(APPEND sites "${site}")
    elseif(event STREQUAL "start" AND NOT task STREQUAL "0")
        list(APPEND started "${task}")
    elseif(event STREQUAL "finish")
        list(APPEND finished "${task}")
    endif()
endforeach()
set(expected_spawn 8)
set(expected_finish 8)
set(expected_send 7)
set(expected_receive 7)
foreach(event IN ITEMS spawn finish send receive)
    if(NOT count_${event} EQUAL expected_${event})
        message(FATAL_ERROR "trace events: expected ${expected_${event}} '${event}' events, got ${count_${event}}")
    endif()
endforeach()
foreach(list_name IN ITEMS spawned started finished)
    list(SORT ${list_name} COMPARE NATURAL)
    if(NOT "${${list_name}}" STREQUAL "1;2;3;4;5;6;7;8")
        message(FATAL_ERROR "trace events: tasks ${list_name}: ${${list_name}}; expected each of 1 to 8 once")
    endif()
endforeach()
foreach(site_count IN ITEMS "spawn-sites.nra:27:17=5" "spawn-sites.nra:29:25=1" "spawn-sites.nra:14:9=1" "spawn-sites.nra:15:9=1")
    string(REPLACE "=" ";" site_and_count "${site_count}")
    list(GET site_and_count 0 site_name)
    list(GET site_and_count 1 site_expected)
    set(matching "${sites}")
    list(FILTER matching INCLUDE REGEX "^${site_name}$")
    list(LENGTH matching site_found)
    if(NOT site_found EQUAL site_expected)
        message(FATAL_ERROR "trace events: ${site_name} spawned ${site_found} tasks, expected ${site_expected}")
    endif()
endforeach()
neura(timed_trace run --trace-events trace-wall.jsonl --trace-wall-time spawn-sites.nvr)
file(READ "${TEST_DIR}/trace-wall.jsonl" wall_trace)
string(REGEX REPLACE ",\"wall_ns\":[0-9]+" "" without_wall "${wall_trace}")
if(NOT wall_trace MATCHES "\"wall_ns\":[0-9]+" OR NOT without_wall STREQUAL "${trace}")
    message(FATAL_ERROR "trace events: --trace-wall-time should add wall_ns and nothing else")
endif()

# The profile lists each spawn site once with its task count.
neura(profiled run --profile spawn-sites.nvr)
foreach(site IN ITEMS "27:17  tasks 5 " "14:9  tasks 1 " "15:9  tasks 1 " "29:25  tasks 1 ")
    string(REGEX MATCHALL "\n  spawn-sites.nra:${site}" found_sites "${profiled_stderr}")
    list(LENGTH found_sites site_count)
    if(NOT site_count EQUAL 1)
        message(FATAL_ERROR "profile: expected the spawn site ${site} once, found ${site_count}\n${profiled_stderr}")
    endif()
endforeach()
string(REGEX MATCHALL "\n  spawn-sites.nra:[0-9:]+  tasks" all_sites "${profiled_stderr}")
list(LENGTH all_sites all_site_count)
if(NOT all_site_count EQUAL 4 OR NOT profiled_stderr MATCHES "\n  root  tasks 1 ")
    message(FATAL_ERROR "profile: expected the root and four spawn sites\n${profiled_stderr}")
endif()

# Limits and their statuses.
neura(limited run --max-tasks 16 task-limit.nvr)
if(NOT limited_status STREQUAL "137" OR NOT limited_stdout STREQUAL "5\n" OR
   NOT limited_stderr MATCHES "trap: task limit exceeded: spawning another task \\(task 20 spawned at task-limit.nra:10:22 by task 19 ")
    message(FATAL_ERROR "task-limit: expected the task limit trap\n${limited_status}\n${limited_stdout}\n${limited_stderr}")
endif()
if(NOT limited_stderr MATCHES " \\.\\.\\. 7 more spawns \\.\\.\\. ")
    message(FATAL_ERROR "task-limit: a long spawn chain is not abbreviated\n${limited_stderr}")
endif()
foreach(option IN ITEMS --max-tasks --task-quantum --max-queued-messages --max-pending-requests)
    foreach(value IN ITEMS 0 -1 x 18446744073709551616)
        neura(bad run ${option} ${value} fan-out.nvr)
        if(bad_status STREQUAL "0" OR NOT bad_stdout STREQUAL "")
            message(FATAL_ERROR "${option} ${value} was accepted")
        endif()
    endforeach()
endforeach()
foreach(command IN ITEMS build check emit-ir disassemble)
    foreach(option IN ITEMS "--max-tasks;4" "--task-quantum;4" "--max-queued-messages;4"
            "--max-pending-requests;4" "--task-dump")
        neura(bad ${command} ${option} "${programs}/fan-out.nra" -o refused.nvr)
        # build records the limits only in a native executable's policy.
        set(refusal "applies only to run and test")
        if(command STREQUAL "build" AND NOT option STREQUAL "--task-dump")
            set(refusal "applies only with --native")
        endif()
        if(bad_status STREQUAL "0" OR NOT bad_stderr MATCHES "${refusal}")
            message(FATAL_ERROR "${command} accepted ${option}\n${bad_stderr}")
        endif()
    endforeach()
endforeach()

# Task dumps. A trap prints the trapping task and its spawn chain always,
# and the whole tree with --task-dump.
neura(dump run --task-dump child-trap.nvr)
if(NOT dump_status STREQUAL "136" OR
   NOT dump_stderr MATCHES "^task 0  root  parked: join of task 1\n    [^\n]*join at std/concurrent/task.nra:[0-9:]+\n    Main.main at child-trap.nra:20:13\n" OR
   NOT dump_stderr MATCHES "\n  task 1  spawned at child-trap.nra:18:24  parked: join of task 2\n" OR
   NOT dump_stderr MATCHES "\n    task 2  spawned at child-trap.nra:10:21  running\n        divide at child-trap.nra:6:[0-9]+\n" OR
   NOT dump_stderr MATCHES "child-trap.nvr: trap: source arithmetic failure")
    message(FATAL_ERROR "child-trap: unexpected task dump\n${dump_stderr}")
endif()
neura(json run --task-dump=json child-trap.nvr)
if(NOT json_status STREQUAL "136" OR
   NOT json_stderr MATCHES "^{\"tasks\":\\[{\"id\":0,\"parent\":null,\"spawned_at\":null,\"state\":\"parked: join of task 1\"" OR
   NOT json_stderr MATCHES "{\"id\":2,\"parent\":1,\"spawned_at\":\"child-trap.nra:10:21\",\"state\":\"running\",\"stack\":\\[\"divide at child-trap.nra:6:[0-9]+\"")
    message(FATAL_ERROR "child-trap: unexpected JSON task dump\n${json_stderr}")
endif()
neura(bad run --task-dump=xml child-trap.nvr)
if(bad_status STREQUAL "0" OR NOT bad_stderr MATCHES "--task-dump expects text or json")
    message(FATAL_ERROR "--task-dump=xml was accepted")
endif()
# Without source map or names the dump shows function and block numbers.
neura(bare run --task-dump child-trap.bare.nvr)
if(NOT bare_stderr MATCHES "\n    task 2  spawned at function [0-9]+ block [0-9]+  running\n        function [0-9]+ block [0-9]+\n")
    message(FATAL_ERROR "child-trap: the dump of a bare image names no function and block\n${bare_stderr}")
endif()
# A frame of a generated value member has no source line of its own: the
# trap, the text dump and the JSON dump name the line of the nearest frame
# that has one, as the caller's. Without a source map they name none.
must("value-member-trap" build "${SOURCE_DIR}/tests/concurrency/value-member-trap.nra" -o value-member-trap.nvr)
neura(member run --max-frames 64 --task-dump value-member-trap.nvr)
if(NOT member_status STREQUAL "139" OR
   NOT member_stderr MATCHES "\n  task 1  spawned at value-member-trap.nra:21:25  running\n      aggregate to_string called from value-member-trap.nra:14:24\n" OR
   NOT member_stderr MATCHES "value-member-trap.nvr: trap: frame depth limit exceeded: [^\n]* block [0-9]+ called from value-member-trap.nra:14:24\n$")
    message(FATAL_ERROR "value-member-trap: unexpected task dump or trap\n${member_stderr}")
endif()
neura(member_json run --max-frames 64 --task-dump=json value-member-trap.nvr)
if(NOT member_json_stderr MATCHES "\"spawned_at\":\"value-member-trap.nra:21:25\",\"state\":\"running\",\"stack\":\\[\"aggregate to_string called from value-member-trap.nra:14:24\"")
    message(FATAL_ERROR "value-member-trap: unexpected JSON task dump\n${member_json_stderr}")
endif()
must("value-member-trap bare" build --no-source-map "${SOURCE_DIR}/tests/concurrency/value-member-trap.nra" -o value-member-trap.bare.nvr)
neura(member_bare run --max-frames 64 value-member-trap.bare.nvr)
if(NOT member_bare_status STREQUAL "139" OR NOT member_bare_stderr MATCHES "trap: frame depth limit exceeded: [^\n]* block [0-9]+\n$")
    message(FATAL_ERROR "value-member-trap without a source map\n${member_bare_stderr}")
endif()
# A trap inside a tier 2 region (an inline state operation that faults, after
# which tier 1 runs the block again) writes one dump, at the trap's block,
# exactly as tier 0 does: the dump is written when the fault becomes the
# run's trap, not when a region raises and catches it.
must("region-trap" build "${SOURCE_DIR}/tests/concurrency/region-trap.nra" -o region-trap.nvr)
neura(trap0 run --tier=0 --task-dump region-trap.nvr)
if(NOT trap0_status STREQUAL "139" OR NOT trap0_stderr MATCHES "trap: index out of bounds: index 3000 for length 3000")
    message(FATAL_ERROR "region-trap at tier 0: status ${trap0_status}\n${trap0_stderr}")
endif()
string(REGEX MATCHALL "task 0  root  running\n" trap0_dumps "${trap0_stderr}")
list(LENGTH trap0_dumps trap0_count)
if(NOT trap0_count EQUAL 1)
    message(FATAL_ERROR "region-trap at tier 0: ${trap0_count} dumps\n${trap0_stderr}")
endif()
foreach(variant IN ITEMS "default" "eager" "eager-interpreter" "programs")
    set(environment "")
    if(variant STREQUAL "eager")
        set(environment NEURA_TIER_EAGER=1)
    elseif(variant STREQUAL "eager-interpreter")
        set(environment NEURA_TIER_EAGER=1 NEURA_JIT=off)
    elseif(variant STREQUAL "programs")
        set(environment NEURA_TIER_EAGER=1 NEURA_TIER_PROGRAMS=1)
    endif()
    execute_process(
        COMMAND "${CMAKE_COMMAND}" -E env ${environment} "${NEURA}" run ${collector} --task-dump --tier-stats region-trap.nvr
        WORKING_DIRECTORY "${TEST_DIR}"
        RESULT_VARIABLE tiered_status
        OUTPUT_VARIABLE tiered_stdout
        ERROR_VARIABLE tiered_stderr)
    string(REGEX REPLACE "(^|\n)tier: [^\n]*" "" tiered_dump "${tiered_stderr}")
    if(NOT tiered_status STREQUAL trap0_status OR NOT tiered_stdout STREQUAL trap0_stdout OR
       NOT tiered_dump STREQUAL trap0_stderr OR NOT tiered_stderr MATCHES "\\(in regions [1-9]")
        message(FATAL_ERROR "region-trap (${variant}): the trap or its task dump differs from tier 0's, or no "
                            "region ran\n--- tier 0:\n${trap0_stderr}\n--- ${variant}:\n${tiered_stderr}")
    endif()
endforeach()

# SIGQUIT asks a running image for a dump and the run continues to its end.
# The run must outlast two seconds of wall time, so it stays on the reference
# tier, whose speed the step limit was chosen for.
if(UNIX)
    must("spin" build "${SOURCE_DIR}/tests/concurrency/spin.nra" -o spin.nvr)
    execute_process(
        COMMAND sh -c "\"$0\" run --tier=0 --max-steps 30000000 spin.nvr 2> spin.err & pid=$!; sleep 1; kill -QUIT $pid; sleep 1; kill -QUIT $pid; wait $pid; echo $? > spin.status" "${NEURA}"
        WORKING_DIRECTORY "${TEST_DIR}"
        RESULT_VARIABLE shell_status)
    file(READ "${TEST_DIR}/spin.err" spin_err)
    file(READ "${TEST_DIR}/spin.status" spin_status)
    string(STRIP "${spin_status}" spin_status)
    string(REGEX MATCHALL "task 0  root  parked: join of task 1\n" dumps "${spin_err}")
    list(LENGTH dumps dump_count)
    if(NOT spin_status STREQUAL "152" OR NOT dump_count EQUAL 2 OR
       NOT spin_err MATCHES "\n  task 1  spawned at spin.nra:15:27  running\n      spin at spin.nra:[0-9:]+\n" OR
       NOT spin_err MATCHES "trap: step limit exceeded")
        message(FATAL_ERROR "spin: expected two SIGQUIT dumps and then the step limit (status ${spin_status})\n${spin_err}")
    endif()
    # An image without tasks answers at its next host request.
    must("hello" run hello.nvr)
elseif(WIN32)
    # Ctrl+Break, the counterpart of SIGQUIT's Ctrl+\ (W10). The run is
    # started in a process group of its own, which receives CTRL_BREAK_EVENT
    # from the helper through the console they share.
    find_program(break_python NAMES python python3 NO_CACHE)
    if(break_python)
        # Not the Microsoft Store's alias, which only offers to install it.
        execute_process(COMMAND "${break_python}" -I -c "import sys; print(sys.version_info[0])"
            RESULT_VARIABLE python_status OUTPUT_VARIABLE python_major ERROR_QUIET OUTPUT_STRIP_TRAILING_WHITESPACE)
    endif()
    if(NOT break_python OR NOT python_status STREQUAL "0" OR NOT python_major STREQUAL "3")
        message(FATAL_ERROR "spin: the Ctrl+Break case needs CPython 3 on PATH")
    endif()
    file(WRITE "${TEST_DIR}/ctrl-break.py" [=[
import ctypes
import signal
import subprocess
import sys
import time

neura, image, errors = sys.argv[1:4]
kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
kernel32.GetConsoleWindow.restype = ctypes.c_void_p
user32 = ctypes.WinDLL("user32")
user32.ShowWindow.argtypes = [ctypes.c_void_p, ctypes.c_int]
# A console event reaches only processes on the same console: a test runner
# started without one gives the helper and the run a new, hidden one.
if not kernel32.GetConsoleWindow():
    kernel32.AllocConsole()
    window = kernel32.GetConsoleWindow()
    if window:
        user32.ShowWindow(window, 0)
with open(errors, "wb") as stream:
    child = subprocess.Popen([neura, "run", "--tier=0", "--max-steps", "30000000", image],
                             stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=stream,
                             creationflags=subprocess.CREATE_NEW_PROCESS_GROUP)
    for _ in range(2):
        time.sleep(1)
        child.send_signal(signal.CTRL_BREAK_EVENT)
    print(child.wait())
]=])
    must("spin" build "${SOURCE_DIR}/tests/concurrency/spin.nra" -o spin.nvr)
    execute_process(
        COMMAND "${break_python}" -I ctrl-break.py "${NEURA}" spin.nvr spin.err
        WORKING_DIRECTORY "${TEST_DIR}"
        RESULT_VARIABLE helper_status
        OUTPUT_VARIABLE spin_status
        ERROR_VARIABLE helper_stderr)
    file(READ "${TEST_DIR}/spin.err" spin_err)
    string(STRIP "${spin_status}" spin_status)
    string(REGEX MATCHALL "task 0  root  parked: join of task 1\n" dumps "${spin_err}")
    list(LENGTH dumps dump_count)
    if(NOT helper_status STREQUAL "0" OR NOT spin_status STREQUAL "152" OR NOT dump_count EQUAL 2 OR
       NOT spin_err MATCHES "\n  task 1  spawned at spin.nra:15:27  running\n      spin at spin.nra:[0-9:]+\n" OR
       NOT spin_err MATCHES "trap: step limit exceeded")
        message(FATAL_ERROR "spin: expected two Ctrl+Break dumps and then the step limit (status ${spin_status})\n"
                            "${spin_err}\n${helper_stderr}")
    endif()
    # An image without tasks answers at its next host request.
    must("hello" run hello.nvr)
endif()

# The event trace is opened in place, so a symbolic link at its path is refused and its target stays as it was.
if(UNIX)
    file(WRITE "${TEST_DIR}/victim.txt" "untouched\n")
    file(CREATE_LINK "${TEST_DIR}/victim.txt" "${TEST_DIR}/link.events" SYMBOLIC)
    neura(linked run --trace-events link.events fan-out.nvr)
    file(READ "${TEST_DIR}/victim.txt" victim)
    if(linked_status STREQUAL "0" OR NOT linked_stderr MATCHES "cannot write link.events: it is a symbolic link" OR
       NOT victim STREQUAL "untouched\n")
        message(FATAL_ERROR "--trace-events followed a symbolic link (status ${linked_status})\n${linked_stderr}\n${victim}")
    endif()
elseif(WIN32)
    # Every reparse point is refused. A symbolic link needs Developer Mode or
    # a privilege; without them the case uses a junction, which needs neither.
    file(WRITE "${TEST_DIR}/victim.txt" "untouched\n")
    file(READ "${TEST_DIR}/victim.txt" victim_before)
    file(MAKE_DIRECTORY "${TEST_DIR}/victim-dir")
    file(CREATE_LINK "${TEST_DIR}/victim.txt" "${TEST_DIR}/link.events" SYMBOLIC RESULT link_result)
    if(NOT link_result STREQUAL "0")
        execute_process(COMMAND cmd /d /c mklink /J link.events victim-dir
            WORKING_DIRECTORY "${TEST_DIR}"
            RESULT_VARIABLE junction_status
            OUTPUT_QUIET
            ERROR_VARIABLE junction_error)
        if(NOT junction_status STREQUAL "0")
            message(FATAL_ERROR "--trace-events: cannot create a symbolic link (${link_result}) or a junction\n"
                                "${junction_error}")
        endif()
    endif()
    neura(linked run --trace-events link.events fan-out.nvr)
    file(READ "${TEST_DIR}/victim.txt" victim)
    file(GLOB victim_dir_entries "${TEST_DIR}/victim-dir/*")
    # The link itself, never its target.
    execute_process(COMMAND cmd /d /c rmdir link.events WORKING_DIRECTORY "${TEST_DIR}" OUTPUT_QUIET ERROR_QUIET)
    file(REMOVE "${TEST_DIR}/link.events")
    if(linked_status STREQUAL "0" OR NOT linked_stderr MATCHES "cannot write link.events: it is a symbolic link" OR
       NOT victim STREQUAL victim_before OR victim_dir_entries)
        message(FATAL_ERROR "--trace-events followed a link (status ${linked_status})\n${linked_stderr}\n${victim}")
    endif()
endif()

# A deadline stops a task that never parks and is the only one that can run.
# A step limit bounds the run in case the deadline is never seen.
foreach(quantum IN ITEMS 1 1024)
    must("busy-deadline" build "${SOURCE_DIR}/tests/concurrency/busy-deadline.nra" -o busy-deadline.nvr)
    neura(busy run --max-steps 2000000000 --task-quantum ${quantum} busy-deadline.nvr)
    if(NOT busy_status STREQUAL "0" OR NOT busy_stdout STREQUAL "busy task stopped: true\n" OR NOT busy_stderr STREQUAL "")
        message(FATAL_ERROR "busy-deadline, quantum ${quantum}: status ${busy_status}\n${busy_stdout}\n${busy_stderr}")
    endif()
endforeach()

# A select that keeps taking `_` arms its timer arm, so the arm fires although
# the task never parks (Concurrency.md section 6). The program spawns, so its
# loop has polls. A recorded run replays to the same output.
foreach(quantum IN ITEMS 1 1024)
    must("busy-select-timer" build "${SOURCE_DIR}/tests/concurrency/busy-select-timer.nra" -o busy-select-timer.nvr)
    neura(selecting run --allow-clock --task-quantum ${quantum} --record busy-select-${quantum}.trace
          busy-select-timer.nvr)
    if(NOT selecting_status STREQUAL "0" OR NOT selecting_stdout STREQUAL "timer arm fired: true\n" OR
       NOT selecting_stderr STREQUAL "")
        message(FATAL_ERROR "busy-select-timer, quantum ${quantum}: status ${selecting_status}\n${selecting_stdout}\n"
                            "${selecting_stderr}")
    endif()
    neura(replayed run --deny-all --replay busy-select-${quantum}.trace busy-select-timer.nvr)
    if(NOT replayed_status STREQUAL "0" OR NOT replayed_stdout STREQUAL selecting_stdout)
        message(FATAL_ERROR "busy-select-timer, quantum ${quantum}: the replay differs (status ${replayed_status})\n"
                            "${replayed_stdout}\n${replayed_stderr}")
    endif()
endforeach()

# An armed timer is a root until it fires (Concurrency.md section 6), so
# collection never removes a deadline. The same create-and-drop loop records
# the same trace at a heap limit that makes the collector run often and at
# one that leaves it nearly idle, in every tier; with long deadlines the
# armed timers fill a small heap and trap with HeapLimit at the same step in
# every tier.
must("dropped-timers" build "${SOURCE_DIR}/tests/concurrency/dropped-timers.nra" -o dropped-timers.nvr)
set(timer_tiers "--tier=0" "--tier=1" "--tier=2|--jit=off")
# Windows has no JIT (`--jit=on` is refused there), so it runs the other three.
if(NOT WIN32)
    list(APPEND timer_tiers "--tier=2|--jit=on")
endif()
set(timer_reference "")
foreach(tier IN LISTS timer_tiers)
    string(REPLACE "|" ";" tier_options "${tier}")
    foreach(limit IN ITEMS 1100 100000)
        neura(dropped run --allow-clock --virtual-time ${tier_options} --max-heap-cells ${limit}
              --record dropped-${limit}.trace dropped-timers.nvr -- 50 5)
        if(NOT dropped_status STREQUAL "0" OR NOT dropped_stdout MATCHES "armed and dropped 50 timers\n$")
            message(FATAL_ERROR "dropped-timers ${tier} ${limit}: status ${dropped_status}\n${dropped_stdout}\n"
                                "${dropped_stderr}")
        endif()
        file(READ "${TEST_DIR}/dropped-${limit}.trace" dropped_trace)
        if(timer_reference STREQUAL "")
            set(timer_reference "${dropped_trace}")
        elseif(NOT dropped_trace STREQUAL timer_reference)
            message(FATAL_ERROR "dropped-timers ${tier} ${limit}: the trace depends on the heap limit or the tier")
        endif()
    endforeach()
    neura(filled run --allow-clock --virtual-time ${tier_options} --max-heap-cells 3000 --stats dropped-timers.nvr
          -- 2000 60000)
    string(REGEX MATCH "trap: heap limit exceeded[^\n]*" filled_trap "${filled_stderr}")
    string(REGEX MATCH "steps [0-9]+" filled_steps "${filled_stderr}")
    if(NOT filled_status STREQUAL "137" OR filled_trap STREQUAL "")
        message(FATAL_ERROR "dropped-timers ${tier}, long deadlines: expected HeapLimit (137), got ${filled_status}\n"
                            "${filled_stderr}")
    endif()
    if(NOT DEFINED filled_reference)
        set(filled_reference "${filled_steps} ${filled_trap}")
    elseif(NOT "${filled_steps} ${filled_trap}" STREQUAL filled_reference)
        message(FATAL_ERROR "dropped-timers ${tier}, long deadlines: ${filled_steps} ${filled_trap}, "
                            "not ${filled_reference}")
    endif()
endforeach()

# The deadline a task armed by taking `_` ends with the task, unless another
# task waits on the timer: an orphaned 60 s timer leaves a deadlock at once,
# without a clock reading, and a handed-over one is armed again by its new
# waiter and fires. The same traces in every tier.
must("armed-task" build "${SOURCE_DIR}/tests/concurrency/armed-task.nra" -o armed-task.nvr)
unset(orphan_reference)
unset(handed_reference)
foreach(tier IN LISTS timer_tiers)
    string(REPLACE "|" ";" tier_options "${tier}")
    neura(orphan run --allow-clock --virtual-time ${tier_options} --record orphan.trace armed-task.nvr -- orphan)
    file(READ "${TEST_DIR}/orphan.trace" orphan_trace)
    if(NOT orphan_status STREQUAL "134" OR NOT orphan_stderr MATCHES "deadlock: all tasks are parked" OR
       orphan_trace MATCHES "\nclock ")
        message(FATAL_ERROR "armed-task orphan ${tier}: status ${orphan_status}\n${orphan_stderr}\n${orphan_trace}")
    endif()
    neura(handed run --allow-clock --virtual-time ${tier_options} --record handed.trace armed-task.nvr -- handed)
    file(READ "${TEST_DIR}/handed.trace" handed_trace)
    if(NOT handed_status STREQUAL "0" OR NOT handed_stdout STREQUAL "armed through _: true\nthe handed timer: Fired\n" OR
       NOT handed_trace MATCHES "\nclock [0-9]+ 60000000000\n")
        message(FATAL_ERROR "armed-task handed ${tier}: status ${handed_status}\n${handed_stdout}\n${handed_trace}")
    endif()
    if(NOT DEFINED orphan_reference)
        set(orphan_reference "${orphan_trace}")
        set(handed_reference "${handed_trace}")
    elseif(NOT orphan_trace STREQUAL orphan_reference OR NOT handed_trace STREQUAL handed_reference)
        message(FATAL_ERROR "armed-task ${tier}: a trace differs between tiers")
    endif()
endforeach()

# A program that never spawns sees a scope deadline in a busy select: its
# loop polls because the program uses tasks, and a poll ends the turn while
# the deadline is armed. Without polls the step limit would end the run.
foreach(quantum IN ITEMS 1 1024)
    must("busy-select" build "${SOURCE_DIR}/tests/concurrency/busy-select.nra" -o busy-select.nvr)
    neura(select run --max-steps 2000000000 --task-quantum ${quantum} busy-select.nvr)
    if(NOT select_status STREQUAL "0" OR NOT select_stdout STREQUAL "deadline seen after spinning: true\n" OR
       NOT select_stderr STREQUAL "")
        message(FATAL_ERROR "busy-select, quantum ${quantum}: status ${select_status}\n${select_stdout}\n${select_stderr}")
    endif()
endforeach()

# The spawn-less twin of busy-select-timer: the program uses a select and a
# timer, so its loop has polls even without a spawn, and the arm fires. As for
# the spawned twin, a recorded run replays with --deny-all to the same output;
# here in every tier of timer_tiers as well.
must("busy-select-timer-spawnless" build "${SOURCE_DIR}/tests/concurrency/busy-select-timer-spawnless.nra"
     -o busy-select-timer-spawnless.nvr)
foreach(tier IN LISTS timer_tiers)
    string(REPLACE "|" ";" tier_options "${tier}")
    foreach(quantum IN ITEMS 1 1024)
        neura(spawnless run --allow-clock ${tier_options} --task-quantum ${quantum}
              --record spawnless-${quantum}.trace busy-select-timer-spawnless.nvr)
        if(NOT spawnless_status STREQUAL "0" OR NOT spawnless_stdout STREQUAL "timer arm fired: true\n" OR
           NOT spawnless_stderr STREQUAL "")
            message(FATAL_ERROR "busy-select-timer-spawnless ${tier}, quantum ${quantum}: status ${spawnless_status}\n"
                                "${spawnless_stdout}\n${spawnless_stderr}")
        endif()
        neura(spawnless_replay run --deny-all ${tier_options} --replay spawnless-${quantum}.trace
                     busy-select-timer-spawnless.nvr)
        if(NOT spawnless_replay_status STREQUAL "0" OR NOT spawnless_replay_stdout STREQUAL spawnless_stdout)
            message(FATAL_ERROR "busy-select-timer-spawnless ${tier}, quantum ${quantum}: the replay differs "
                                "(status ${spawnless_replay_status})\n${spawnless_replay_stdout}\n"
                                "${spawnless_replay_stderr}")
        endif()
    endforeach()
endforeach()

# Started host requests through Std.Concurrent.Pending (Concurrency.md
# section 6). Every trace of a run that starts a request is version 4, and
# each started sleep's request line carries `started`.
function(check_started_trace label trace_file)
    file(READ "${trace_file}" text)
    if(NOT text MATCHES "^neura-trace 4\n" OR NOT text MATCHES "\nrequest neura\\.clock\\.sleep 2 [^\n]* started\n")
        message(FATAL_ERROR "${label}: not a version 4 trace with a started sleep\n${text}")
    endif()
endfunction()

# A started request completes while its task computes (real time). The run
# is recorded and replays with --deny-all to the same output.
must("started-while-computing" build "${SOURCE_DIR}/tests/concurrency/started-while-computing.nra"
     -o started-while-computing.nvr)
foreach(quantum IN ITEMS 1 1024)
    neura(computing run --allow-clock --task-quantum ${quantum} --record computing-${quantum}.trace
          started-while-computing.nvr)
    if(NOT computing_status STREQUAL "0" OR NOT computing_stdout STREQUAL
       "the started sleep completed while the task computed: true\nits result is Ok: true\na second wait is Ok: true\n")
        message(FATAL_ERROR "started-while-computing, quantum ${quantum}: status ${computing_status}\n"
                            "${computing_stdout}\n${computing_stderr}")
    endif()
    check_started_trace("started-while-computing" "${TEST_DIR}/computing-${quantum}.trace")
    neura(replayed run --deny-all --replay computing-${quantum}.trace started-while-computing.nvr)
    if(NOT replayed_status STREQUAL "0" OR NOT replayed_stdout STREQUAL computing_stdout)
        message(FATAL_ERROR "started-while-computing, quantum ${quantum}: the replay differs\n${replayed_stdout}")
    endif()
endforeach()

# Cancellation of a started request: by its scope's cancel, and by the end of
# the task that started it. Neither waits for the 60 s deadline: the traces
# have no clock reading at 60 s, and the cancelled delivery is recorded. The
# same traces in every tier, and each replays.
must("request-scope-end" build "${SOURCE_DIR}/tests/concurrency/request-scope-end.nra" -o request-scope-end.nvr)
unset(cancelled_reference)
unset(finished_reference)
foreach(tier IN LISTS timer_tiers)
    string(REPLACE "|" ";" tier_options "${tier}")
    neura(cancelled run --allow-clock --virtual-time ${tier_options} --record cancelled.trace request-scope-end.nvr
          -- cancel)
    file(READ "${TEST_DIR}/cancelled.trace" cancelled_trace)
    if(NOT cancelled_status STREQUAL "0" OR NOT cancelled_stdout STREQUAL "the started sleep: Cancelled\n" OR
       cancelled_trace MATCHES "\nclock [0-9]+ 60[0-9]{9}\n" OR NOT cancelled_trace MATCHES "\ndeliver [0-9]+ [0-9]+ cancelled\n")
        message(FATAL_ERROR "request-scope-end cancel ${tier}: status ${cancelled_status}\n${cancelled_stdout}\n"
                            "${cancelled_trace}")
    endif()
    check_started_trace("request-scope-end cancel ${tier}" "${TEST_DIR}/cancelled.trace")
    neura(cancelled_replay run --deny-all --replay cancelled.trace request-scope-end.nvr -- cancel)
    if(NOT cancelled_replay_status STREQUAL "0" OR NOT cancelled_replay_stdout STREQUAL cancelled_stdout)
        message(FATAL_ERROR "request-scope-end cancel ${tier}: the replay differs\n${cancelled_replay_stdout}")
    endif()
    neura(finished run --allow-clock --virtual-time ${tier_options} --record finished.trace request-scope-end.nvr
          -- finish)
    file(READ "${TEST_DIR}/finished.trace" finished_trace)
    if(NOT finished_status STREQUAL "134" OR NOT finished_stderr MATCHES "deadlock: all tasks are parked" OR
       finished_trace MATCHES "\nclock " OR NOT finished_trace MATCHES "\ndeliver [0-9]+ [0-9]+ cancelled\n")
        message(FATAL_ERROR "request-scope-end finish ${tier}: status ${finished_status}\n${finished_stderr}\n"
                            "${finished_trace}")
    endif()
    neura(finished_replay run --deny-all --replay finished.trace request-scope-end.nvr -- finish)
    if(NOT finished_replay_status STREQUAL "134")
        message(FATAL_ERROR "request-scope-end finish ${tier}: the replay ended with ${finished_replay_status}")
    endif()
    if(NOT DEFINED cancelled_reference)
        set(cancelled_reference "${cancelled_trace}")
        set(finished_reference "${finished_trace}")
    elseif(NOT cancelled_trace STREQUAL cancelled_reference OR NOT finished_trace STREQUAL finished_reference)
        message(FATAL_ERROR "request-scope-end ${tier}: a trace differs between tiers")
    endif()
endforeach()

# Misuses the compiler allows and the runtime traps (Concurrency.md section
# 6.1): a Pending reaching another task through a join result or a Guarded
# state (132), and a wait after abandon (134); the same in every tier.
must("started-misuse" build "${SOURCE_DIR}/tests/concurrency/started-misuse.nra" -o started-misuse.nvr)
set(misuse_join_status 132)
set(misuse_join_message "invalid task operation: not a started host request")
set(misuse_guarded_status 132)
set(misuse_guarded_message "invalid task operation: a started host request belongs to the task that started it")
set(misuse_guarded-cancel_status 132)
set(misuse_guarded-cancel_message "${misuse_guarded_message}")
set(misuse_guarded-abandon_status 132)
set(misuse_guarded-abandon_message "${misuse_guarded_message}")
set(misuse_locked_status 132)
set(misuse_locked_message "${misuse_guarded_message}")
set(misuse_abandon_status 134)
set(misuse_abandon_message "invalid state: the started request was abandoned")
foreach(tier IN LISTS timer_tiers)
    string(REPLACE "|" ";" tier_options "${tier}")
    foreach(mode IN ITEMS join guarded locked guarded-cancel guarded-abandon abandon)
        neura(misuse run --allow-clock --virtual-time ${tier_options} started-misuse.nvr -- ${mode})
        if(NOT misuse_status STREQUAL "${misuse_${mode}_status}" OR NOT misuse_stdout STREQUAL "" OR
           NOT misuse_stderr MATCHES "${misuse_${mode}_message}")
            message(FATAL_ERROR "started-misuse ${mode} ${tier}: status ${misuse_status}\n${misuse_stdout}\n${misuse_stderr}")
        endif()
    endforeach()
endforeach()

# The members a select calls, called by hand (select-by-hand.nra): each
# finisher gives its operation's typed result for a code, and one that would
# take a value nothing delivered traps (132); a select reports a send to a
# closed channel and a timer that has not fired as such; the same in every
# tier.
must("select-by-hand" build "${SOURCE_DIR}/tests/concurrency/select-by-hand.nra" -o select-by-hand.nvr)
set(by_hand_typed "send_selected(0): Sent
send_selected(1): Closed
send_selected(4294967295): Cancelled
receive_selected(1): closed
receive_selected(2): cancelled
receive_selected(4294967295): cancelled
nothing was delivered: closed
closed, receive_selected(1): closed
closed, send_selected(0): Sent
closed, send: Closed
timer wait_selected(0): Fired
timer wait_selected(1): Cancelled
timer wait_selected(4294967295): Cancelled
pending wait_selected(0): ok
pending wait_selected(4294967295): ok
")
set(by_hand_honest "send arm, closed before: Closed
send arm, closed while waiting: Closed
timer arm not ready: default
timer arm not ready: default
timer arm not ready: value 0
timer arm not ready: value 1
")
set(by_hand_take "invalid task operation: no received value of the slot's type to take")
set(by_hand_join-finished_stdout "7\n")
set(by_hand_receive-after_stdout "value 5\n")
foreach(tier IN LISTS timer_tiers)
    string(REPLACE "|" ";" tier_options "${tier}")
    neura(by_hand run --allow-clock --virtual-time ${tier_options} select-by-hand.nvr -- typed)
    if(NOT by_hand_status STREQUAL "0" OR NOT by_hand_stdout STREQUAL "${by_hand_typed}" OR NOT by_hand_stderr STREQUAL "")
        message(FATAL_ERROR "select-by-hand typed ${tier}: status ${by_hand_status}\n${by_hand_stdout}\n${by_hand_stderr}")
    endif()
    neura(by_hand run --allow-clock --virtual-time ${tier_options} select-by-hand.nvr -- honest)
    if(NOT by_hand_status STREQUAL "0" OR NOT by_hand_stdout STREQUAL "${by_hand_honest}" OR NOT by_hand_stderr STREQUAL "")
        message(FATAL_ERROR "select-by-hand honest ${tier}: status ${by_hand_status}\n${by_hand_stdout}\n${by_hand_stderr}")
    endif()
    foreach(mode IN ITEMS join-unfinished join-finished join-cancelled receive-empty receive-after receive-closed)
        neura(by_hand run --allow-clock --virtual-time ${tier_options} select-by-hand.nvr -- ${mode})
        if(NOT by_hand_status STREQUAL "132" OR NOT by_hand_stdout STREQUAL "${by_hand_${mode}_stdout}" OR
           NOT by_hand_stderr MATCHES "${by_hand_take}")
            message(FATAL_ERROR "select-by-hand ${mode} ${tier}: status ${by_hand_status}\n${by_hand_stdout}\n${by_hand_stderr}")
        endif()
    endforeach()
endforeach()

# A Pending program builds to the same image from source and through its .nir
# (the verifier's started-request rules accept honest lowered NeuraIR).
must("started-requests nir" emit-ir "${programs}/started-requests.nra" -o started-requests.nir)
must("started-requests from nir" build started-requests.nir -o started-requests-nir.nvr)
must("started-requests from source" build "${programs}/started-requests.nra" -o started-requests-src.nvr)
same_bytes("started-requests through .nir" started-requests-nir.nvr started-requests-src.nvr)

# --record with an explicit --max-held-answer-cells, for a task program that
# starts no request: the trace is written as before, since no held answer
# exercised the limit.
must("tasks-nostart" build "${SOURCE_DIR}/tests/concurrency/tasks-nostart.nra" -o tasks-nostart.nvr)
neura(nostart run --record nostart.trace --max-held-answer-cells 100 tasks-nostart.nvr)
file(READ "${TEST_DIR}/nostart.trace" nostart_trace)
if(NOT nostart_status STREQUAL "0" OR NOT nostart_stdout STREQUAL "42\n" OR
   NOT nostart_trace MATCHES "^neura-trace 3\n" OR nostart_trace MATCHES "max-held-answer-cells")
    message(FATAL_ERROR "tasks-nostart: status ${nostart_status}\n${nostart_stdout}\n${nostart_stderr}\n${nostart_trace}")
endif()
neura(nostart_replay run --deny-all --replay nostart.trace tasks-nostart.nvr)
if(NOT nostart_replay_status STREQUAL "0" OR NOT nostart_replay_stdout STREQUAL "42\n")
    message(FATAL_ERROR "tasks-nostart replay: status ${nostart_replay_status}\n${nostart_replay_stderr}")
endif()

# Reflection cannot build a Pending: the class is
# ReflectPolicy.Strip and its seal is outside the reflection universe.
must("pending-reflect" build "${SOURCE_DIR}/tests/concurrency/pending-reflect.nra" -o pending-reflect.nvr)
neura(reflected run --allow-clock --virtual-time pending-reflect.nvr)
if(NOT reflected_status STREQUAL "134" OR NOT reflected_stdout STREQUAL
   "seal types in the universe: 0\ndescriptor Pending.Pending<Result<Unit>>\n" OR
   NOT reflected_stderr MATCHES "reflection: the type cannot be constructed with these arguments")
    message(FATAL_ERROR "pending-reflect: status ${reflected_status}\n${reflected_stdout}\n${reflected_stderr}")
endif()

# Native code beside a start, a select arm and a wait: the same output, steps
# and trace in every tier, and under --jit=on the loop's region runs as
# machine code (--tier-stats).
must("started-native" build "${SOURCE_DIR}/tests/concurrency/started-native.nra" -o started-native.nvr)
unset(native_reference)
foreach(tier IN LISTS timer_tiers)
    string(REPLACE "|" ";" tier_options "${tier}")
    neura(native run --allow-clock --virtual-time --stats --tier-stats ${tier_options} --record native.trace
          started-native.nvr)
    file(READ "${TEST_DIR}/native.trace" native_trace)
    string(REGEX MATCH "stats: steps [0-9]+" native_steps "${native_stderr}")
    if(NOT native_status STREQUAL "0" OR NOT native_stdout MATCHES "^total [0-9]+, started 201, selected 201, waited 201\n$")
        message(FATAL_ERROR "started-native ${tier}: status ${native_status}\n${native_stdout}\n${native_stderr}")
    endif()
    check_started_trace("started-native ${tier}" "${TEST_DIR}/native.trace")
    if(NOT DEFINED native_reference)
        set(native_reference "${native_stdout}${native_steps}${native_trace}")
    elseif(NOT "${native_stdout}${native_steps}${native_trace}" STREQUAL native_reference)
        message(FATAL_ERROR "started-native ${tier}: output, steps or trace differ between tiers")
    endif()
    neura(native_replay run --deny-all --replay native.trace started-native.nvr)
    if(NOT native_replay_status STREQUAL "0" OR NOT native_replay_stdout STREQUAL native_stdout)
        message(FATAL_ERROR "started-native ${tier}: the replay differs\n${native_replay_stdout}")
    endif()
endforeach()
# Where tier 3 runs natively (Linux x86-64) a task image runs its hot code as
# a function program on the IR interpreter, so --jit=on compiles no region.
# With NEURA_TIER3=off no function program forms, the loop's region is
# compiled, and machine code runs beside the start, the arm and the wait: the
# same output, steps and trace, and --tier-stats shows native entries.
if(NOT WIN32)
    execute_process(
        COMMAND "${CMAKE_COMMAND}" -E env NEURA_TIER3=off "${NEURA}" run --allow-clock --virtual-time --stats
                --tier-stats --tier=2 --jit=on --record native-regions.trace started-native.nvr
        WORKING_DIRECTORY "${TEST_DIR}" RESULT_VARIABLE regions_status OUTPUT_VARIABLE regions_stdout
        ERROR_VARIABLE regions_stderr)
    file(READ "${TEST_DIR}/native-regions.trace" regions_trace)
    string(REGEX MATCH "stats: steps [0-9]+" regions_steps "${regions_stderr}")
    if(NOT regions_status STREQUAL "0" OR NOT "${regions_stdout}${regions_steps}${regions_trace}" STREQUAL native_reference)
        message(FATAL_ERROR "started-native, regions on the JIT: status ${regions_status}, output, steps or trace "
                            "differ\n${regions_stdout}\n${regions_stderr}")
    endif()
    string(REGEX MATCH "jit on: [0-9]+ regions compiled[^\n]*" regions_jit "${regions_stderr}")
    string(REGEX MATCH "entries native [0-9]+" regions_native "${regions_jit}")
    if(regions_jit MATCHES "^jit on: 0 regions" OR regions_native STREQUAL "" OR regions_native STREQUAL "entries native 0")
        message(FATAL_ERROR "started-native: no region ran as machine code\n${regions_stderr}")
    endif()
    message(STATUS "started-native, NEURA_TIER3=off --jit=on: ${regions_jit}")
endif()

message(STATUS "concurrency programs: ${fixture_count} fixtures, ${compared} quantum comparisons")
