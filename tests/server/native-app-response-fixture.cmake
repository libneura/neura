execute_process(COMMAND "${NEURA}" build "${PROGRAM}" -o "${IMAGE}"
    TIMEOUT 60 RESULT_VARIABLE COMPILED)
if(NOT COMPILED STREQUAL "0")
    message(FATAL_ERROR "native App response fixture failed to compile: ${COMPILED}")
endif()
execute_process(COMMAND "${HARNESS}" "${IMAGE}" TIMEOUT 15 RESULT_VARIABLE RAN)
if(NOT RAN STREQUAL "0")
    message(FATAL_ERROR "native App response fixture failed: ${RAN}")
endif()
