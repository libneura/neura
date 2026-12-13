if(NOT DEFINED NEURA OR NOT DEFINED REPLAY_TEST OR NOT DEFINED SOURCE_DIR OR NOT DEFINED TEST_DIR)
    message(FATAL_ERROR "Provide NEURA, REPLAY_TEST, SOURCE_DIR, and TEST_DIR")
endif()

file(MAKE_DIRECTORY "${TEST_DIR}")
set(images)
foreach(fixture IN ITEMS reference-clock reference-sleep)
    set(image "${TEST_DIR}/${fixture}.nvr")
    execute_process(COMMAND "${NEURA}" build
        "${SOURCE_DIR}/tests/concurrency/replay/${fixture}.nra" -o "${image}"
        WORKING_DIRECTORY "${TEST_DIR}" TIMEOUT 45 COMMAND_ERROR_IS_FATAL ANY)
    list(APPEND images "${image}")
endforeach()
execute_process(COMMAND "${REPLAY_TEST}" ${images}
    WORKING_DIRECTORY "${TEST_DIR}" TIMEOUT 30 COMMAND_ERROR_IS_FATAL ANY)

# The normal CTest lane checks each profile repeatedly. Dedicated runs may
# raise repetition count (up to the test binary's explicit cap) without
# renaming this evidence to the general-parallel qualification corpus.
if(NOT DEFINED CORPUS_REPEATS)
    set(CORPUS_REPEATS 4)
endif()
execute_process(COMMAND "${REPLAY_TEST}" ${images} "${CORPUS_REPEATS}"
    WORKING_DIRECTORY "${TEST_DIR}" TIMEOUT 90 COMMAND_ERROR_IS_FATAL ANY)
