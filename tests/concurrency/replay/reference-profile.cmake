if(NOT DEFINED NEURA OR NOT DEFINED REPLAY_TEST OR NOT DEFINED SOURCE_DIR OR NOT DEFINED TEST_DIR)
    message(FATAL_ERROR "Provide NEURA, REPLAY_TEST, SOURCE_DIR, and TEST_DIR")
endif()

file(MAKE_DIRECTORY "${TEST_DIR}")
set(image "${TEST_DIR}/reference-clock.nvr")
execute_process(COMMAND "${NEURA}" build
    "${SOURCE_DIR}/tests/concurrency/replay/reference-clock.nra" -o "${image}"
    WORKING_DIRECTORY "${TEST_DIR}" TIMEOUT 60 COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${REPLAY_TEST}" "${image}"
    WORKING_DIRECTORY "${TEST_DIR}" TIMEOUT 30 COMMAND_ERROR_IS_FATAL ANY)
