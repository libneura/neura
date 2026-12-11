# C imports (ForeignInterop.md, C imports): build programs that import
# tests/native/mathops.h with the static libmathops.a and the system's
# stdlib.h, run them, and check the image's NATV section, reproducible
# builds, .nir round trips, assembly, decompilation, and the diagnostics for
# unsupported inputs. On Windows the fixture archive contains COFF objects.
foreach(variable NEURA SOURCE_DIR TEST_DIR NATIVE_DIR C_COMPILER)
    if(NOT DEFINED ${variable})
        message(FATAL_ERROR "Provide NEURA, SOURCE_DIR, TEST_DIR, NATIVE_DIR, and C_COMPILER")
    endif()
endforeach()
file(REMOVE_RECURSE "${TEST_DIR}")
file(MAKE_DIRECTORY "${TEST_DIR}")
set(tests "${SOURCE_DIR}/tests/c-import")
file(COPY "${tests}/c-import.nra" "${tests}/qsort.nra" "${tests}/nullability.nra" "${tests}/nullability.h"
     "${tests}/nullability-inner.h" "${tests}/umbrella.nra" "${tests}/umbrella.h" "${tests}/_umbrella.h"
     "${tests}/_umbrella_inner.h" "${tests}/umbrella-plain.h" "${tests}/reserved-names.h"
     "${tests}/collisions.h" "${tests}/collisions.c" "${tests}/collisions.nra" "${tests}/collisions.out"
     "${tests}/system-headers.nra" "${tests}/system-headers.out" "${tests}/unmapped.h"
     "${tests}/inline-clash.h" "${tests}/inline-clash.nra" "${tests}/inline-clash.out"
     "${SOURCE_DIR}/tests/native/mathops.h"
     "${SOURCE_DIR}/tests/native/mathops.c" "${NATIVE_DIR}/libmathops.a" DESTINATION "${TEST_DIR}")
if(CMAKE_HOST_WIN32)
    # Check toolchain discovery here. windows-coff.cmake passes --cc explicitly.
    unset(ENV{CC})
endif()

function(neura prefix)
    execute_process(COMMAND "${NEURA}" ${ARGN} WORKING_DIRECTORY "${TEST_DIR}"
        RESULT_VARIABLE status OUTPUT_VARIABLE stdout ERROR_VARIABLE stderr ENCODING UTF-8)
    set("${prefix}_status" "${status}" PARENT_SCOPE)
    set("${prefix}_stdout" "${stdout}" PARENT_SCOPE)
    set("${prefix}_stderr" "${stderr}" PARENT_SCOPE)
endfunction()

function(expect_ok prefix)
    neura(${prefix} ${ARGN})
    if(NOT ${prefix}_status STREQUAL "0")
        message(FATAL_ERROR "${ARGN} returned ${${prefix}_status}\n${${prefix}_stdout}${${prefix}_stderr}")
    endif()
    set("${prefix}_stdout" "${${prefix}_stdout}" PARENT_SCOPE)
endfunction()

function(expect_error source pattern)
    file(WRITE "${TEST_DIR}/rejected.nra" "${source}")
    file(REMOVE "${TEST_DIR}/rejected.nvr")
    neura(rejected build rejected.nra -o rejected.nvr)
    if(rejected_status STREQUAL "0" OR NOT rejected_stderr MATCHES "${pattern}" OR EXISTS "${TEST_DIR}/rejected.nvr")
        message(FATAL_ERROR "expected a build error matching '${pattern}', got status ${rejected_status}\n"
                            "${rejected_stderr}")
    endif()
endfunction()

# Programs and their output.
foreach(name IN ITEMS c-import qsort nullability umbrella)
    file(READ "${tests}/${name}.out" expected)
    expect_ok(build build ${name}.nra -o ${name}.nvr)
    expect_ok(run run --allow-native ${name}.nvr)
    if(NOT run_stdout STREQUAL expected)
        message(FATAL_ERROR "${name}: output differs:\n${run_stdout}")
    endif()
endforeach()

# The retired expression form of a C header import is E0275, whose fix
# writes the import statement of the rewrite table (Modules.md, Imports).
file(READ "${tests}/c-import.nra" program)
set(expression_form "let mathops = import:c(\"mathops.h\", \"libmathops.a\");")
set(statement_form "import c(\"mathops.h\", \"libmathops.a\") as mathops;")
string(REPLACE "${statement_form}" "${expression_form}" expression_program "${program}")
if(expression_program STREQUAL program)
    message(FATAL_ERROR "c-import.nra does not import mathops.h with an import statement")
endif()
file(WRITE "${TEST_DIR}/expression-form.nra" "${expression_program}")
neura(retired check expression-form.nra)
if(retired_status STREQUAL "0" OR NOT retired_stderr MATCHES "error\\[E0275\\]")
    message(FATAL_ERROR "the expression form of a C header import is not E0275:\n${retired_stderr}")
endif()
expect_ok(fixed check --fix --fix-only=E0275 expression-form.nra)
file(READ "${TEST_DIR}/expression-form.nra" fixed_program)
if(NOT fixed_program STREQUAL program)
    message(FATAL_ERROR "E0275's fix of the C header import wrote:\n${fixed_program}")
endif()

# A repeated build reproduces the image, the image round-trips through
# assembly, and a .nir build carries the native library.
expect_ok(again build c-import.nra -o again.nvr)
execute_process(COMMAND "${CMAKE_COMMAND}" -E compare_files "${TEST_DIR}/c-import.nvr" "${TEST_DIR}/again.nvr"
                RESULT_VARIABLE different)
if(NOT different STREQUAL "0")
    message(FATAL_ERROR "repeating the build changed the image")
endif()
# An image does not depend on the directory it was built in. qsort.nra
# imports the system's stdlib.h, so the module generated for it has a header
# outside the program's directory: the source map's common directory must not
# widen to the file system root and label the program with the builder's path,
# and the module itself is labeled <c-import>/<file name>. The same program
# built from two other directories gives the same bytes, by the source route
# and by the .nir route (emit-ir, then build the .nir), and no image holds
# either directory.
foreach(place IN ITEMS here/first there/second/deeper)
    file(MAKE_DIRECTORY "${TEST_DIR}/${place}")
    file(COPY "${tests}/qsort.nra" DESTINATION "${TEST_DIR}/${place}")
    foreach(step IN ITEMS "build|qsort.nra|qsort.nvr" "emit-ir|qsort.nra|qsort.nir" "build|qsort.nir|qsort-nir.nvr")
        string(REPLACE "|" ";" step "${step}")
        list(GET step 0 verb)
        list(GET step 1 input)
        list(GET step 2 output)
        execute_process(COMMAND "${NEURA}" ${verb} ${input} -o ${output} WORKING_DIRECTORY "${TEST_DIR}/${place}"
            RESULT_VARIABLE status OUTPUT_VARIABLE stdout ERROR_VARIABLE stderr ENCODING UTF-8)
        if(NOT status STREQUAL "0")
            message(FATAL_ERROR "${verb} ${input} in ${place} returned ${status}\n${stdout}${stderr}")
        endif()
    endforeach()
    # A label is the path without its drive and its leading slash.
    string(REGEX REPLACE "^([A-Za-z]:)?/" "" without_drive "${TEST_DIR}/${place}")
    string(HEX "${without_drive}" place_hex)
    string(HEX "<c-import>/stdlib.h.Stdlib.nra" label_hex)
    foreach(image IN ITEMS qsort.nvr qsort-nir.nvr)
        file(READ "${TEST_DIR}/${place}/${image}" image_hex HEX)
        string(FIND "${image_hex}" "${place_hex}" held)
        if(NOT held EQUAL -1)
            message(FATAL_ERROR "${image} built in ${TEST_DIR}/${place} holds that directory")
        endif()
        string(FIND "${image_hex}" "${label_hex}" labeled)
        if(labeled EQUAL -1)
            message(FATAL_ERROR "${image} built in ${place} does not label its C import module <c-import>/stdlib.h.Stdlib.nra")
        endif()
    endforeach()
    execute_process(COMMAND "${CMAKE_COMMAND}" -E compare_files "${TEST_DIR}/${place}/qsort.nvr"
                    "${TEST_DIR}/${place}/qsort-nir.nvr" RESULT_VARIABLE different)
    if(NOT different STREQUAL "0")
        message(FATAL_ERROR "the .nir route gave another image than the source route in ${place}")
    endif()
endforeach()
foreach(image IN ITEMS qsort.nvr qsort-nir.nvr)
    execute_process(COMMAND "${CMAKE_COMMAND}" -E compare_files "${TEST_DIR}/here/first/${image}"
                    "${TEST_DIR}/there/second/deeper/${image}" RESULT_VARIABLE different)
    if(NOT different STREQUAL "0")
        message(FATAL_ERROR "the same program built in two directories gave different ${image}")
    endif()
endforeach()

expect_ok(dis disassemble c-import.nvr -o c-import.nvra)
expect_ok(asm assemble c-import.nvra -o reassembled.nvr)
execute_process(COMMAND "${CMAKE_COMMAND}" -E compare_files "${TEST_DIR}/c-import.nvr"
                "${TEST_DIR}/reassembled.nvr" RESULT_VARIABLE different)
if(NOT different STREQUAL "0")
    message(FATAL_ERROR "the image does not round-trip through assembly")
endif()
expect_ok(nir emit-ir c-import.nra -o c-import.nir)
expect_ok(from_nir build --cc compiler-must-not-be-used c-import.nir -o from-nir.nvr)
expect_ok(nir_run run --allow-native from-nir.nvr)
file(READ "${tests}/c-import.out" expected)
if(NOT nir_run_stdout STREQUAL expected)
    message(FATAL_ERROR "the image built from .nir behaves differently:\n${nir_run_stdout}")
endif()
expect_ok(decompiled decompile c-import.nvr)
if(NOT decompiled_stdout MATCHES "native library \"[^\"]+\", [0-9]+ bytes  \\[opaque" OR
   NOT decompiled_stdout MATCHES "native symbol \"neura_inline_mathops_square\"")
    message(FATAL_ERROR "decompilation should show the native library as an opaque region")
endif()
expect_ok(check check c-import.nra)

# With native code denied the first native call traps; on another target the
# embedded library cannot load.
neura(denied run --deny-native c-import.nvr)
if(NOT denied_status STREQUAL "134" OR NOT denied_stderr MATCHES "native access denied: the native capability is not granted")
    message(FATAL_ERROR "a run with --deny-native should trap with 134\n${denied_stderr}")
endif()
file(READ "${TEST_DIR}/c-import.nvra" assembly)
string(REGEX REPLACE "native-library \"[^\"]+\"" "native-library \"riscv64-unknown-elf\"" assembly "${assembly}")
file(WRITE "${TEST_DIR}/foreign.nvra" "${assembly}")
expect_ok(foreign_asm assemble foreign.nvra -o foreign.nvr)
neura(foreign run --allow-native foreign.nvr)
if(NOT foreign_status STREQUAL "134" OR NOT foreign_stderr MATCHES "native embedded library load failed")
    message(FATAL_ERROR "an image linked for another target should fail to load its library\n${foreign_stderr}")
endif()

# The generated bindings, with the test directory replaced.
expect_ok(bindings c-bindings --linked mathops.h)
string(REPLACE "${TEST_DIR}/" "" bindings "${bindings_stdout}")
file(READ "${tests}/mathops.bindings" expected_bindings)
if(NOT bindings STREQUAL expected_bindings)
    file(WRITE "${TEST_DIR}/mathops.bindings" "${bindings}")
    message(FATAL_ERROR "c-bindings output differs from tests/c-import/mathops.bindings; see "
                        "${TEST_DIR}/mathops.bindings")
endif()

# A C name that is a reserved word gets '_' wherever the importer declares it:
# the generated class names its fields without a receiver (write_to), so a
# field is renamed like a function or a parameter. The module then checks
# without E0284.
expect_ok(reserved c-bindings reserved-names.h)
foreach(line IN ITEMS "export let last_: int32 = 0;" "segment.set_int32(4, last_);"
        "export let select_ = func(last_: int32, with_: c_segment.MemorySegment?) -> int32 {"
        "find_or_trap(\"select\")" "export let List_ = class ("
        "export let count_of = func(items: c_segment.MemorySegment?, name: c_segment.MemorySegment?) -> int32 {")
    string(FIND "${reserved_stdout}" "${line}" found)
    if(found EQUAL -1)
        message(FATAL_ERROR "c-bindings reserved-names.h lacks '${line}':\n${reserved_stdout}")
    endif()
endforeach()
foreach(word IN ITEMS record last virtual extension defer using scope spawn select iterator loop unless with mut
        sealed synchronized)
    string(FIND "${reserved_stdout}" "export let ${word}_: int32 = 0;" found)
    if(found EQUAL -1)
        message(FATAL_ERROR "c-bindings reserved-names.h does not rename the field '${word}':\n${reserved_stdout}")
    endif()
endforeach()
# A pointer declared _Nonnull is never absent; any other pointer is
# MemorySegment?, absent for the null pointer (ForeignInterop.md, C imports).
expect_ok(qualified c-bindings nullability.h)
foreach(line IN ITEMS "export let strlen = func(text: c_segment.MemorySegment) -> uint64 {"
        "export let memchr = func(base: c_segment.MemorySegment, value: int32, count: uint64) -> c_segment.MemorySegment? {"
        "compare: c_segment.MemorySegment) -> void {")
    string(FIND "${qualified_stdout}" "${line}" found)
    if(found EQUAL -1)
        message(FATAL_ERROR "c-bindings nullability.h lacks '${line}':\n${qualified_stdout}")
    endif()
endforeach()
# A _Nonnull pointer argument is tested by the import itself, whatever
# segments the library can make: address 0 traps before the call.
foreach(line IN ITEMS "export let strlen = func(text: c_segment.MemorySegment) -> uint64 {\n        return c_value.as_uint64(neura_call_strlen().invoke(neura_present(text)));"
        "or func(text: string) -> uint64 {\n        return c_value.as_uint64(neura_call_strlen().invoke(text));"
        "neura_call_qsort().invoke(neura_present(base), count, width, neura_present(compare));"
        "let neura_segment: c_segment.MemorySegment? = if (segment.address() == 0) nil else segment;")
    string(FIND "${qualified_stdout}" "${line}" found)
    if(found EQUAL -1)
        message(FATAL_ERROR "c-bindings nullability.h does not test a _Nonnull argument: lacks '${line}':\n"
                            "${qualified_stdout}")
    endif()
endforeach()

file(WRITE "${TEST_DIR}/reserved.nra"
     "import c(\"reserved-names.h\") as r;\nimport Std.DynamicForeign.MemorySegment as m;\n"
     "const first = func(s: r.span, at: m.MemorySegment) -> int32 => r.select_(s.last_, at);\n"
     "const empty = func -> r.List_ => r.List_.of(0);\n")
neura(reserved_check check reserved.nra)
if(NOT reserved_check_status STREQUAL "0" OR NOT reserved_check_stderr STREQUAL "")
    message(FATAL_ERROR "a program importing reserved-names.h should check:\n${reserved_check_stderr}")
endif()

# A C name that the generated module uses itself is renamed like a reserved
# word, with trailing underscores, and the renamed declaration still binds to
# its own C field, parameter, or symbol: collisions.nra writes and reads every
# renamed field against a C library, at each tier. The header that the library
# and the program import has a field for every member and local name of a
# generated struct class, enumerators, functions and parameters called like the
# module's own names, and a function and a struct tag with one name.
# (Windows takes archives of COFF objects: windows-coff.cmake builds those.)
if(NOT CMAKE_HOST_WIN32)
    execute_process(COMMAND "${C_COMPILER}" -c -fPIC -O1 collisions.c -o collisions.o WORKING_DIRECTORY "${TEST_DIR}"
                    RESULT_VARIABLE compiled)
    execute_process(COMMAND "${CMAKE_AR}" rcs libcollisions.a collisions.o WORKING_DIRECTORY "${TEST_DIR}"
                    RESULT_VARIABLE archived)
    if(NOT compiled STREQUAL "0" OR NOT archived STREQUAL "0")
        message(FATAL_ERROR "building libcollisions.a failed")
    endif()
    file(READ "${tests}/collisions.out" expected)
    expect_ok(collisions_build build collisions.nra -o collisions.nvr)
    foreach(tier 0 1 2)
        neura(collisions run --tier=${tier} --allow-native collisions.nvr)
        if(NOT collisions_status STREQUAL "0" OR NOT collisions_stdout STREQUAL expected)
            message(FATAL_ERROR "collisions.nra at tier ${tier}: status ${collisions_status}\n${collisions_stdout}${collisions_stderr}")
        endif()
    endforeach()
    # The module says which names it spelled differently from C.
    expect_ok(collided c-bindings collisions.h)
    foreach(line IN ITEMS "// Renamed: read as read__ (a field of struct members: the generated code uses this name)"
            "// Renamed: record as record__ (a field of struct words: a Neura reserved word)"
            "// Renamed: early as early_ (struct early: a declaration of the ordinary namespace has this name)"
            "// Renamed: get_counter as get_counter_ (the reader of the global counter: another name of the module is spelled like this)"
            "// Renamed: neura_arena as neura_arena_ (a parameter of weigh: the generated code uses this name)"
            "export let early = func(x: int32) -> int32 {"
            "export let read_: int32 = 0;")
        string(FIND "${collided_stdout}" "${line}" found)
        if(found EQUAL -1)
            message(FATAL_ERROR "c-bindings collisions.h lacks '${line}':\n${collided_stdout}")
        endif()
    endforeach()
endif()

# The wrapper that a static inline function is called through has a name of its
# own, which no declaration of the translation unit has: the header declares
# neura_inline_sq itself, so the wrapper of sq takes another name.
if(NOT CMAKE_HOST_WIN32)
    file(READ "${tests}/inline-clash.out" expected)
    expect_ok(clash_build build inline-clash.nra -o inline-clash.nvr)
    expect_ok(clash_run run --allow-native inline-clash.nvr)
    if(NOT clash_run_stdout STREQUAL expected)
        message(FATAL_ERROR "inline-clash.nra: output differs:\n${clash_run_stdout}")
    endif()
endif()

# A use of a C declaration that the import does not map is an error that names
# the declaration and says why it is not imported, for every kind of
# declaration the importer leaves out. Each entry is the member a program
# names, then the text its error holds (an @ stands for a semicolon).
set(unmapped_uses
    "either|a union, which is not imported"
    "anon_union|a union, which is not imported"
    "either_t|a union, which is not imported"
    "has_union|a struct whose field u is a union"
    "has_anonymous_union|a struct with an anonymous union member"
    "has_anonymous_struct|a struct with an anonymous struct member"
    "take_union|parameter e is a union"
    "give_union|its result is a union"
    "get_global_union|a global whose type is a union@ only global_union_segment is imported"
    "get_global_array|a global whose type is the C type int.3.@ only global_array_segment is imported"
    "get_global_thread_local|a thread-local global"
    "global_thread_local_segment|a thread-local global"
    "global_static_segment|a static global, which has no symbol outside its header"
    "static_function|a static function, which has no symbol outside its header"
    "without_prototype|a function declared without a prototype"
    "handler_t|a typedef of int .*, which is written as that type"
    "wide_t|a typedef of long long, which is written as that type"
    "color|an enumeration, whose enumerators are imported as constants of its integer type"
    "opaque|a struct whose definition is not visible"
    "EMPTY|a macro with no value"
    "VARIADIC|a function-like macro"
    "long_double_result|its result is long double"
    "complex_result|its result is _Complex"
    "wide_result|its result is a 128-bit integer"
    "flexible|flexible array member items")
foreach(use IN LISTS unmapped_uses)
    string(REPLACE "|" ";" use "${use}")
    list(GET use 0 member)
    list(GET use 1 reason)
    string(REPLACE "@" ";" reason "${reason}")
    expect_error("import c(\"unmapped.h\") as c;\nconst main = func() -> int { let x = c.${member}; return 0; };\n"
                 "the C declaration '${member}' was not imported: it is ${reason}")
endforeach()
# What the header does map is imported beside them.
file(WRITE "${TEST_DIR}/unmapped-ok.nra"
     "import c(\"unmapped.h\") as c;\nconst main = func() -> int { let x = c.ordinary_function; let y = c.RED; return 0; };\n")
neura(unmapped_ok check unmapped-ok.nra)
if(NOT unmapped_ok_status STREQUAL "0")
    message(FATAL_ERROR "unmapped.h should import its ordinary declarations:\n${unmapped_ok_stderr}")
endif()

# The system headers of the C library import and check, and one function of
# each can be called. The check is for Linux with glibc, where stdio.h's
# struct _IO_cookie_io_functions_t has a field called read: the headers' own
# declarations differ on macOS and Windows, which other jobs cover.
if(CMAKE_HOST_SYSTEM_NAME STREQUAL "Linux" AND EXISTS "/usr/include/stdio.h")
    file(READ "${tests}/system-headers.out" expected)
    expect_ok(system_build build system-headers.nra -o system-headers.nvr)
    expect_ok(system_run run --allow-native system-headers.nvr)
    if(NOT system_run_stdout STREQUAL expected)
        message(FATAL_ERROR "system-headers.nra: output differs:\n${system_run_stdout}")
    endif()
endif()

# Diagnostics.
set(prefix "import Std.Program as program;\nimport c(\"mathops.h\", \"libmathops.a\") as m;\n")
set(body "export let Main = module:program.Entry (\n    export override let main = func(args: string[]) -> program.ExitCode {\n")
set(tail "        return program.ExitCode.Ok;\n    };\n);\n")
expect_error("${prefix}${body}        m.MATHOPS_TWICE(2);\n${tail}"
             "the C declaration 'MATHOPS_TWICE' was not imported: it is a function-like macro")
expect_error("${prefix}${body}        let flags = new m.mathops_flags();\n${tail}"
             "the C declaration 'mathops_flags' was not imported: it is bit-field ready")
# A function declared in a header that the imported one includes is not part
# of the import, and the error says where it is declared.
expect_error("import Std.Program as program;\nimport c(\"nullability.h\") as n;\n${body}        n.abs(1);\n${tail}"
             "the C declaration 'abs' was not imported: it is declared in nullability-inner.h, not in the imported header nullability.h")
# An umbrella header imports the declarations of the underscore headers it
# includes, and still not those of an include whose name has no underscore.
expect_error("import Std.Program as program;\nimport c(\"umbrella.h\") as u;\n${body}        u.atoi(\"1\");\n${tail}"
             "the C declaration 'atoi' was not imported: it is declared in umbrella-plain.h, not in the imported header umbrella.h")
expect_error("import c(\"no-such-header.h\") as missing;\n" "cannot find C header 'no-such-header.h'")
expect_error("import c(\"mathops.h\", \"libmathops.so\") as shared;\n" "cannot find C library|links static libraries")
file(COPY "${NATIVE_DIR}/libmathops.so" DESTINATION "${TEST_DIR}")
expect_error("import c(\"mathops.h\", \"libmathops.so\") as shared;\n"
             "a C import links static libraries \\(.a, .lib\\) and object files")
if(NOT CMAKE_HOST_WIN32)
    execute_process(COMMAND "${C_COMPILER}" -c -fno-PIC -O1 mathops.c -o nopic.o WORKING_DIRECTORY "${TEST_DIR}"
                    RESULT_VARIABLE compiled)
    if(compiled STREQUAL "0")
        execute_process(COMMAND "${CMAKE_AR}" rcs libnopic.a nopic.o WORKING_DIRECTORY "${TEST_DIR}")
        file(WRITE "${TEST_DIR}/nopic.nra" "import Std.Program as program;\nimport c(\"mathops.h\", \"libnopic.a\") as m;\n${body}        m.add(1, 2);\n${tail}")
        neura(nopic build nopic.nra -o nopic.nvr)
        if(nopic_status STREQUAL "0")
            message(STATUS "the toolchain linked a non-PIC archive into a shared object; no diagnostic to check")
        elseif(NOT nopic_stderr MATCHES "linking the native library of the C imports failed" OR
               NOT nopic_stderr MATCHES "compiled with -fPIC")
            message(FATAL_ERROR "a non-PIC archive should fail to link with a -fPIC hint\n${nopic_stderr}")
        endif()
    endif()
endif()

# A null result is the absent MemorySegment?, and a null result of a
# function declared _Nonnull traps at the call (ForeignInterop.md, C imports).
if(NOT CMAKE_HOST_WIN32)
    file(WRITE "${TEST_DIR}/results.h" "void * _Nonnull never_null(int give);\nvoid *maybe(int give);\n")
    file(WRITE "${TEST_DIR}/results.c"
         "#include <stddef.h>\nstatic int cell;\nvoid *never_null(int give) { return give ? (void *)&cell : NULL; }\n"
         "void *maybe(int give) { return give ? (void *)&cell : NULL; }\n")
    execute_process(COMMAND "${C_COMPILER}" -c -fPIC -O1 results.c -o results.o WORKING_DIRECTORY "${TEST_DIR}"
                    RESULT_VARIABLE compiled)
    execute_process(COMMAND "${CMAKE_AR}" rcs libresults.a results.o WORKING_DIRECTORY "${TEST_DIR}"
                    RESULT_VARIABLE archived)
    if(NOT compiled STREQUAL "0" OR NOT archived STREQUAL "0")
        message(FATAL_ERROR "building libresults.a failed")
    endif()
    string(CONCAT results_head "import Std.Io.Console as console;\nimport Std.Program as program;\n"
                     "import c(\"results.h\", \"libresults.a\") as r;\n"
                     "export let Main = module : program.Entry (\n"
                     "    export override let main = func(args: string[]) -> program.ExitCode {\n")
    set(results_tail "        return program.ExitCode.Ok;\n    };\n);\n")
    file(WRITE "${TEST_DIR}/results.nra" "${results_head}"
         "        console.print_line((r.maybe(1) != nil).to_string() + \" \" + (r.maybe(0) != nil).to_string() + \" \"\n"
         "                           + (r.never_null(1).address() != 0).to_string());\n${results_tail}")
    file(WRITE "${TEST_DIR}/null-result.nra" "${results_head}"
         "        console.print_line(r.never_null(0).address().to_string());\n${results_tail}")
    expect_ok(results_build build results.nra -o results.nvr)
    expect_ok(results_build_null build null-result.nra -o null-result.nvr)
    foreach(tier 0 1 2)
        neura(results run --tier=${tier} --allow-native results.nvr)
        if(NOT results_status STREQUAL "0" OR NOT results_stdout STREQUAL "true false true\n")
            message(FATAL_ERROR "a null result should be absent at tier ${tier}:\n${results_stdout}${results_stderr}")
        endif()
        neura(null_result run --tier=${tier} --allow-native null-result.nvr)
        if(null_result_status STREQUAL "0" OR NOT null_result_stderr MATCHES "trap: nil class reference")
            message(FATAL_ERROR "a null _Nonnull result should trap at tier ${tier}:\n${null_result_stderr}")
        endif()
    endforeach()
endif()
# A segment at address 0 passed where the C function declares _Nonnull
# traps instead of reaching C: at the call (nil class reference), or earlier
# where the library refuses to make such a segment (null segment).
file(WRITE "${TEST_DIR}/null-argument.nra"
     "import Std.Io.Console as console;\nimport Std.Program as program;\n"
     "import Std.DynamicForeign.MemorySegment as segments;\nimport c(\"nullability.h\") as nullable;\n"
     "export let Main = module : program.Entry (\n"
     "    export override let main = func(args: string[]) -> program.ExitCode {\n"
     "        let below = segments.of_address(-8) as segments.MemorySegment;\n"
     "        console.print_line(\"before\");\n"
     "        console.print_line(nullable.strlen(below.reinterpret(8).as_slice_from(8)).to_string());\n"
     "        return program.ExitCode.Ok;\n    };\n);\n")
expect_ok(null_argument_build build null-argument.nra -o null-argument.nvr)
foreach(tier 0 1 2)
    neura(null_argument run --tier=${tier} --allow-native null-argument.nvr)
    if(NOT null_argument_stdout STREQUAL "before\n" OR
       NOT null_argument_stderr MATCHES "trap: (nil class reference|explicit program failure \\(trap reason 3\\): invalid argument: null segment)")
        message(FATAL_ERROR "a segment at address 0 should trap before reaching a _Nonnull parameter at tier ${tier}:"
                            " status ${null_argument_status}\n${null_argument_stdout}${null_argument_stderr}")
    endif()
endforeach()
execute_process(COMMAND "${CMAKE_COMMAND}" -E env NEURA_LIBCLANG=/no/such/libclang.so "${NEURA}" check c-import.nra
                WORKING_DIRECTORY "${TEST_DIR}" RESULT_VARIABLE status ERROR_VARIABLE stderr)
if(status STREQUAL "0" OR NOT stderr MATCHES "C imports need libclang")
    message(FATAL_ERROR "a missing libclang should be a diagnostic\n${stderr}")
endif()
message(STATUS "C imports: programs, NATV, reproducibility, .nir, assembly, and diagnostics checked")
