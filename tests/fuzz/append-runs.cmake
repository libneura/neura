# image-fuzz-append-runs (tests/fuzz/README.md, "Managed list runs"): builds the
# fuzzer's append-run seeds and runs `neura_image_fuzz clamps` on them.
if(NOT DEFINED NEURA OR NOT DEFINED FUZZ OR NOT DEFINED SOURCE_DIR OR NOT DEFINED TEST_DIR)
    message(FATAL_ERROR "Provide NEURA, FUZZ, SOURCE_DIR, and TEST_DIR")
endif()
file(REMOVE_RECURSE "${TEST_DIR}")
file(MAKE_DIRECTORY "${TEST_DIR}/seeds")
foreach(seed IN ITEMS append-runs append-run-clamps)
    execute_process(
        COMMAND "${NEURA}" build --no-source-map "${SOURCE_DIR}/tests/fuzz/seeds/${seed}.nra"
                -o "${TEST_DIR}/seeds/${seed}.nvr"
        RESULT_VARIABLE status OUTPUT_QUIET ERROR_VARIABLE error)
    if(NOT status STREQUAL "0")
        message(FATAL_ERROR "building the seed ${seed} failed\n${error}")
    endif()
endforeach()
execute_process(
    COMMAND "${FUZZ}" clamps --seed 1 --iterations 150 "${TEST_DIR}/seeds"
    WORKING_DIRECTORY "${TEST_DIR}"
    RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE output)
message("${output}")
if(NOT status STREQUAL "0")
    message(FATAL_ERROR "neura_image_fuzz clamps failed with status ${status}")
endif()
