execute_process(COMMAND "${NEURA}" build "${PROGRAM}" -o "${IMAGE}"
    TIMEOUT 60 RESULT_VARIABLE COMPILER_STATUS)
if(NOT COMPILER_STATUS STREQUAL "0")
    message(FATAL_ERROR "stepped-host fixture compilation failed: ${COMPILER_STATUS}")
endif()
execute_process(COMMAND "${HARNESS}" "${IMAGE}" TIMEOUT 15 RESULT_VARIABLE REACTOR_STATUS)
if(NOT REACTOR_STATUS STREQUAL "0")
    message(FATAL_ERROR "stepped-host fixture run failed: ${REACTOR_STATUS}")
endif()
