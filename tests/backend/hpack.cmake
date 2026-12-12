# Std.Net.Http.Internal.Huffman and Std.Net.Http.Internal.Hpack, the internal HPACK modules, checked against
# RFC 7541 and, when the runtime has HTTP/2, the host's nghttp2 codec.
#
# A program outside the standard library cannot import an internal module (E0702), so this test copies the
# tools and the standard library into a scratch package and adds tests/backend/hpack/harness.nra to that copy
# as Std.TestSupport.HpackHarness. It builds tests/backend/hpack/main.nra against the package and runs
# tests/backend/hpack/vectors.py, which generates the vectors and checks every result.
#
# Arguments: NEURA (the neura tool), SOURCE_DIR, TEST_DIR, PYTHON.

file(REMOVE_RECURSE "${TEST_DIR}")
file(MAKE_DIRECTORY "${TEST_DIR}/package/bin")
include("${CMAKE_CURRENT_LIST_DIR}/../tools.cmake")
neura_copy_tools("${NEURA}" "${TEST_DIR}/package/bin")
get_filename_component(binary "${NEURA}" NAME)
set(tool "${TEST_DIR}/package/bin/${binary}")
set(library "${TEST_DIR}/package/share/neura/stdlib")
file(COPY "${SOURCE_DIR}/stdlib/" DESTINATION "${library}")
file(MAKE_DIRECTORY "${library}/std/test-support")
configure_file("${CMAKE_CURRENT_LIST_DIR}/hpack/harness.nra" "${library}/std/test-support/hpack-harness.nra"
    COPYONLY)

# The modules stay internal: a program may not import them directly.
foreach(module Huffman Hpack)
    file(WRITE "${TEST_DIR}/direct-${module}.nra" "import Std.Net.Http.Internal.${module} as m;\n")
    execute_process(COMMAND "${tool}" check "${TEST_DIR}/direct-${module}.nra"
        RESULT_VARIABLE direct_result OUTPUT_VARIABLE direct_output ERROR_VARIABLE direct_output)
    if(direct_result EQUAL 0 OR NOT direct_output MATCHES "E0702")
        message(FATAL_ERROR "a program imported Std.Net.Http.Internal.${module} (${direct_result}):\n${direct_output}")
    endif()
endforeach()

execute_process(COMMAND "${tool}" build "${CMAKE_CURRENT_LIST_DIR}/hpack/main.nra" -o "${TEST_DIR}/main.nvr"
    RESULT_VARIABLE build_result OUTPUT_VARIABLE build_output ERROR_VARIABLE build_output)
if(NOT build_result EQUAL 0)
    message(FATAL_ERROR "building the HPACK harness failed (${build_result}):\n${build_output}")
endif()

execute_process(COMMAND "${PYTHON}" "${CMAKE_CURRENT_LIST_DIR}/hpack/vectors.py"
        --neura "${tool}" --image "${TEST_DIR}/main.nvr" --work "${TEST_DIR}/work"
        --source "${SOURCE_DIR}"
    RESULT_VARIABLE vectors_result OUTPUT_VARIABLE vectors_output ERROR_VARIABLE vectors_output)
message(STATUS "${vectors_output}")
if(NOT vectors_result EQUAL 0)
    message(FATAL_ERROR "HPACK vectors failed (${vectors_result})")
endif()
