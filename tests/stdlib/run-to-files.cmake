# Runs the command after `--` and writes its status, standard output and
# standard error to <RESULT>.status, .stdout and .stderr, so that area.cmake
# can start several at once with one execute_process.
set(command)
set(found FALSE)
math(EXPR last "${CMAKE_ARGC} - 1")
foreach(i RANGE ${last})
    if(found)
        list(APPEND command "${CMAKE_ARGV${i}}")
    elseif(CMAKE_ARGV${i} STREQUAL "--")
        set(found TRUE)
    endif()
endforeach()
execute_process(COMMAND ${command} RESULT_VARIABLE status
    OUTPUT_FILE "${RESULT}.stdout" ERROR_FILE "${RESULT}.stderr")
file(WRITE "${RESULT}.status" "${status}")
