if(NOT DEFINED NEURA OR NOT DEFINED CHECK OR NOT DEFINED SOURCE OR NOT DEFINED IMAGE)
    message(FATAL_ERROR "Provide NEURA, CHECK, SOURCE and IMAGE")
endif()
foreach(mode IN ITEMS optimized unoptimized)
    set(flags "")
    if(mode STREQUAL "unoptimized")
        set(flags --no-optimize)
    endif()
    set(target "${IMAGE}.${mode}.nvr")
    set(archive "${IMAGE}.${mode}.nvmt")
    execute_process(COMMAND "${NEURA}" build ${flags} "${SOURCE}" -o "${target}"
        TIMEOUT 30 COMMAND_ERROR_IS_FATAL ANY)
    execute_process(COMMAND "${CHECK}" "${target}" --record-four "${archive}"
        TIMEOUT 30 OUTPUT_VARIABLE record COMMAND_ERROR_IS_FATAL ANY)
    execute_process(COMMAND "${CHECK}" "${target}" --replay-four "${archive}"
        TIMEOUT 30 OUTPUT_VARIABLE replay COMMAND_ERROR_IS_FATAL ANY)
    message(STATUS "${mode}: ${record}${replay}")
endforeach()
