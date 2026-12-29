# Shared by the scripts that compare optimized with unoptimized images:
# cli.cmake and number-sorts.cmake. They set NEURA and TEST_DIR.
function(run_success output)
    execute_process(
        COMMAND "${NEURA}" ${ARGN}
        WORKING_DIRECTORY "${TEST_DIR}"
        RESULT_VARIABLE status
        OUTPUT_VARIABLE stdout
        ERROR_VARIABLE stderr
    )
    if(NOT status STREQUAL "0")
        message(FATAL_ERROR "${ARGN} failed with status ${status}\n${stderr}")
    endif()
    set("${output}" "${stdout}" PARENT_SCOPE)
endfunction()

# Optimized and unoptimized images of the same program must behave alike on
# the NVM: the same stdout, exit status, and trap diagnostic. The diagnostic
# is compared without the image path and the function and block numbers,
# which name the blocks the converter built. The optimized run may consume
# no more steps than the unoptimized one, and no more heap: it completes in
# the smallest --max-heap-cells the unoptimized run completes in, the cells
# reachable at its worst request (docs/IrOptimization.md, "Resources"). The
# peak heap cells --stats reports also count garbage that no collection has
# reclaimed yet, which depends on where the collections fall, so they are
# not compared.
function(normalized_diagnostic output text)
    string(REGEX REPLACE "(^|\n)[^\n]*: trap: " "\\1trap: " text "${text}")
    string(REGEX REPLACE " in function [0-9]+ block [0-9]+" "" text "${text}")
    string(REGEX REPLACE "(^|\n)(stats|gpu): [^\n]*" "" text "${text}")
    set("${output}" "${text}" PARENT_SCOPE)
endfunction()

function(run_image prefix image)
    execute_process(
        COMMAND "${NEURA}" run --stats "${image}" -- ${ARGN}
        WORKING_DIRECTORY "${TEST_DIR}"
        RESULT_VARIABLE status
        OUTPUT_VARIABLE stdout
        ERROR_VARIABLE stderr
    )
    string(REGEX MATCH "stats: steps ([0-9]+), peak heap cells ([0-9]+)" stats "${stderr}")
    if(NOT stats)
        message(FATAL_ERROR "${image} ${ARGN}: no statistics, status ${status}\n${stderr}")
    endif()
    normalized_diagnostic(diagnostic "${stderr}")
    set("${prefix}_status" "${status}" PARENT_SCOPE)
    set("${prefix}_stdout" "${stdout}" PARENT_SCOPE)
    set("${prefix}_diagnostic" "${diagnostic}" PARENT_SCOPE)
    set("${prefix}_steps" "${CMAKE_MATCH_1}" PARENT_SCOPE)
    set("${prefix}_heap" "${CMAKE_MATCH_2}" PARENT_SCOPE)
endfunction()

# Whether `image` run with `arguments` completes within `limit` heap cells:
# the heap limit is the only trap a smaller limit can add.
function(fits_heap output image limit)
    execute_process(
        COMMAND "${NEURA}" run --max-heap-cells "${limit}" "${image}" -- ${ARGN}
        WORKING_DIRECTORY "${TEST_DIR}"
        RESULT_VARIABLE status
        OUTPUT_QUIET
        ERROR_VARIABLE stderr
    )
    if(stderr MATCHES "heap limit exceeded")
        set("${output}" FALSE PARENT_SCOPE)
    else()
        set("${output}" TRUE PARENT_SCOPE)
    endif()
endfunction()

# The smallest --max-heap-cells in which `image` run with ARGN completes, by
# bisection below its peak heap cells `peak`. The peak --stats reports is an
# upper bound on what a run needs (docs/runtime/NVM.md, "Heap"): a run
# completes with the peak as its limit, so each call checks that bound for
# its program, and a run that does not complete there fails the test.
function(least_heap output image peak)
    set(low 0)
    set(high "${peak}")
    fits_heap(fits "${image}" "${high}" ${ARGN})
    if(NOT fits)
        message(FATAL_ERROR "${image} ${ARGN}: does not complete in its own reported peak of ${high} heap cells")
    endif()
    math(EXPR gap "${high} - ${low}")
    while(gap GREATER 1)
        math(EXPR middle "(${low} + ${high}) / 2")
        fits_heap(fits "${image}" "${middle}" ${ARGN})
        if(fits)
            set(high "${middle}")
        else()
            set(low "${middle}")
        endif()
        math(EXPR gap "${high} - ${low}")
    endwhile()
    set("${output}" "${high}" PARENT_SCOPE)
endfunction()

# Builds `source` both ways and compares a run per argument list in ARGN;
# each list separates its arguments with commas, and "-" stands for none.
set(compared_runs 0)
set(cheaper_runs 0)
set(trapped_runs 0)
function(compare_builds source)
    get_filename_component(name "${source}" NAME_WE)
    get_filename_component(directory "${source}" DIRECTORY)
    get_filename_component(directory "${directory}" NAME)
    set(stem "${TEST_DIR}/run-${directory}-${name}")
    run_success(ignored build "${source}" -o "${stem}.nvr")
    run_success(ignored build --no-optimize "${source}" -o "${stem}-unoptimized.nvr")
    foreach(arguments IN LISTS ARGN)
        if(arguments STREQUAL "-")
            set(arguments "")
        endif()
        string(REPLACE "," ";" arguments "${arguments}")
        set(label "${directory}/${name} [${arguments}]")
        run_image(optimized "${stem}.nvr" ${arguments})
        run_image(unoptimized "${stem}-unoptimized.nvr" ${arguments})
        foreach(part IN ITEMS status stdout diagnostic)
            if(NOT optimized_${part} STREQUAL unoptimized_${part})
                message(FATAL_ERROR "${label}: the builds differ in ${part}\n"
                                    "optimized:\n${optimized_${part}}\nunoptimized:\n${unoptimized_${part}}")
            endif()
        endforeach()
        if(optimized_steps GREATER unoptimized_steps)
            message(FATAL_ERROR "${label}: optimization raised the steps: ${unoptimized_steps} -> ${optimized_steps}")
        endif()
        least_heap(unoptimized_least "${stem}-unoptimized.nvr" "${unoptimized_heap}" ${arguments})
        fits_heap(fits "${stem}.nvr" "${unoptimized_least}" ${arguments})
        if(NOT fits)
            least_heap(optimized_least "${stem}.nvr" "${optimized_heap}" ${arguments})
            message(FATAL_ERROR "${label}: optimization raised the heap a run needs: it completes in "
                                "${unoptimized_least} cells unoptimized and in ${optimized_least} optimized")
        endif()
        if(optimized_heap GREATER unoptimized_heap)
            message(STATUS "${label}: peak heap cells ${unoptimized_heap} -> ${optimized_heap}, both complete in "
                           "${unoptimized_least} cells: the difference is garbage not yet collected")
        endif()
        math(EXPR compared_runs "${compared_runs} + 1")
        if(optimized_steps LESS unoptimized_steps)
            math(EXPR cheaper_runs "${cheaper_runs} + 1")
        endif()
        if(optimized_diagnostic MATCHES "trap: ")
            math(EXPR trapped_runs "${trapped_runs} + 1")
        endif()
    endforeach()
    set(compared_runs "${compared_runs}" PARENT_SCOPE)
    set(cheaper_runs "${cheaper_runs}" PARENT_SCOPE)
    set(trapped_runs "${trapped_runs}" PARENT_SCOPE)
endfunction()
