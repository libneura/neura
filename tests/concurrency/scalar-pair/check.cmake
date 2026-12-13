if(NOT DEFINED NEURA OR NOT DEFINED CHECK OR NOT DEFINED SOURCE OR NOT DEFINED IMAGE)
    message(FATAL_ERROR "Provide NEURA, CHECK, SOURCE and IMAGE")
endif()
execute_process(COMMAND "${NEURA}" build "${SOURCE}" -o "${IMAGE}"
    RESULT_VARIABLE built OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT built STREQUAL "0")
    message(FATAL_ERROR "scalar-pair fixture failed to build: ${built}\n${output}\n${error}")
endif()
execute_process(COMMAND "${CHECK}" "${IMAGE}"
    RESULT_VARIABLE tested OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT tested STREQUAL "0")
    message(FATAL_ERROR "scalar-pair test failed: ${tested}\n${output}\n${error}")
endif()
message(STATUS "${output}")
