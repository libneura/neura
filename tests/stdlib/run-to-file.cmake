# Runs COMMAND in DIRECTORY and leaves its result in OUT.status, OUT.stdout
# and OUT.stderr. area.cmake starts several of these at once.
execute_process(COMMAND ${COMMAND} WORKING_DIRECTORY "${DIRECTORY}"
    RESULT_VARIABLE status OUTPUT_FILE "${OUT}.stdout" ERROR_FILE "${OUT}.stderr")
file(WRITE "${OUT}.status" "${status}")
