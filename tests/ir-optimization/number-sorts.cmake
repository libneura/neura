# Compares the sorts of numbers that sort-with-kernels rewrites
# (docs/IrOptimization.md) with the merge sort of the unoptimized build. A
# test of its own beside cli.cmake, which it would make much longer.
if(NOT DEFINED NEURA OR NOT DEFINED SOURCE_DIR OR NOT DEFINED TEST_DIR)
    message(FATAL_ERROR "Provide NEURA, SOURCE_DIR, and TEST_DIR")
endif()

file(MAKE_DIRECTORY "${TEST_DIR}")
include("${CMAKE_CURRENT_LIST_DIR}/compare-builds.cmake")
set(programs "${SOURCE_DIR}/tests/ir-optimization/programs")

# Sorts of numbers: element type, seed, shape and lengths of the lists. The
# short lengths stand alone too, where the heap a longer list needs cannot
# hide what a short one takes.
set(sort_lengths "")
foreach(length RANGE 70)
    string(APPEND sort_lengths ",${length}")
endforeach()
foreach(shape RANGE 5)
    set(sorts "")
    foreach(element IN ITEMS int64 uint64 float64 int32 uint32)
        list(APPEND sorts "${element},7,${shape}${sort_lengths},1000,257")
        if(shape EQUAL 0)
            list(APPEND sorts "${element},9,0,1" "${element},9,0,16" "${element},9,0,17")
        endif()
    endforeach()
    compare_builds("${programs}/number-sorts.nra" ${sorts})
endforeach()
compare_builds("${programs}/number-sorts.nra" same,3,0,0,1,16,17,70 own,3,0,0,1,16,17,70 own-module,3,0,70 own-sort,3,0,70
               counted,3,0,0,1,16,17,70 captured,3,0,70 passed-on,3,0,70 part,3,0,0,1,16,17,70)
compare_builds("${programs}/number-sorts-tasks.nra" -)
# The replacement takes no more steps than the merge sort in the same image,
# and the smallest heap limit it completes in is the merge sort's, at every
# length: both make a buffer above 16.
foreach(element IN ITEMS int64 uint64 float64 int32 uint32)
    string(TOUPPER "${element}" merged)
    set(image "${TEST_DIR}/run-programs-number-sorts.nvr")
    foreach(length IN ITEMS 0 1 2 3 4 5 6 7 8 15 16 17 18 33 70)
        foreach(shape IN ITEMS 0 1)
            run_image(kernel "${image}" "${element}" 5 "${shape}" "${length}")
            run_image(merge "${image}" "${merged}" 5 "${shape}" "${length}")
            if(kernel_steps GREATER merge_steps)
                message(FATAL_ERROR "${length} ${element} values: the kernel sort raised the steps: ${merge_steps} -> ${kernel_steps}")
            endif()
        endforeach()
        least_heap(merge_least "${image}" "${merge_heap}" "${merged}" 5 1 "${length}")
        fits_heap(fits "${image}" "${merge_least}" "${element}" 5 1 "${length}")
        if(NOT fits)
            message(FATAL_ERROR "${length} ${element} values: the kernel sort needs more than the ${merge_least} heap cells of the merge sort")
        endif()
        math(EXPR too_few "${merge_least} - 1")
        fits_heap(fits "${image}" "${too_few}" "${element}" 5 1 "${length}")
        if(fits)
            message(FATAL_ERROR "${length} ${element} values: ${too_few} heap cells stop the merge sort and not the kernel sort")
        endif()
    endforeach()
endforeach()
# The kernels that sort-with-kernels brings into an image are ones every
# runtime since 0.2.0 has, and they do not raise the image's version.
run_success(sorts_text disassemble "${TEST_DIR}/run-programs-number-sorts.nvr")
string(REGEX MATCH "\nnvr [0-9.]+ " sorts_version "${sorts_text}")
string(REGEX MATCHALL "\nkernel [0-9]+ \"neura\\.sort\\.[^\"]*\"" sorts_kernels "${sorts_text}")
list(TRANSFORM sorts_kernels REPLACE "^.*\"(.*)\"$" "\\1")
list(SORT sorts_kernels)
if(NOT sorts_version STREQUAL "\nnvr 1.9 " OR NOT sorts_kernels STREQUAL "neura.sort.f64;neura.sort.i64;neura.sort.u64")
    message(FATAL_ERROR "The image of number-sorts.nra has version '${sorts_version}' and the kernels '${sorts_kernels}'")
endif()
if(cheaper_runs EQUAL 0)
    message(FATAL_ERROR "expected cheaper optimized runs")
endif()
message(STATUS "Compared ${compared_runs} runs of optimized and unoptimized images: ${cheaper_runs} took fewer steps "
               "optimized, none took more steps or needed more heap cells")
