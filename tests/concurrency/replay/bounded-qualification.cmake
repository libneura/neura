if(NOT DEFINED NEURA OR NOT DEFINED REPLAY_TEST OR NOT DEFINED SOURCE OR NOT DEFINED TEST_DIR)
    message(FATAL_ERROR "Provide NEURA, REPLAY_TEST, SOURCE, and TEST_DIR")
endif()
file(MAKE_DIRECTORY "${TEST_DIR}")
set(report "${TEST_DIR}/qualification.json")
set(image "${TEST_DIR}/fixture.nvr")
file(REMOVE "${report}") # A failed new build never leaves a passing old receipt.
execute_process(COMMAND "${NEURA}" build "${SOURCE}" -o "${image}"
    WORKING_DIRECTORY "${TEST_DIR}" TIMEOUT 30 COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${REPLAY_TEST}" --qualification "${image}"
    WORKING_DIRECTORY "${TEST_DIR}" TIMEOUT 50
    RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error OUTPUT_STRIP_TRAILING_WHITESPACE)
if(NOT result STREQUAL "0")
    message(FATAL_ERROR "Bounded replay qualification failed: ${result}\n${output}\n${error}")
endif()
string(JSON schema ERROR_VARIABLE invalid_json GET "${output}" schema)
if(invalid_json OR NOT schema STREQUAL "nvm-bounded-replay-qualification-v1")
    message(FATAL_ERROR "Missing complete bounded replay qualification receipt: ${output}")
endif()
file(WRITE "${report}" "${output}\n")
message(STATUS "${output}")
