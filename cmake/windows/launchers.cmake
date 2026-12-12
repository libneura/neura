# The SDK's standalone PE launcher (docs/design/Windows030.md, W30).
macro(neura_windows_launchers)
    set(neura_launcher_triple "${NEURA_HOST_TRIPLE}")
    set(neura_launcher_directory "lib/neura/launchers/${neura_launcher_triple}")
    add_subdirectory(src/launcher)
endmacro()

# The COFF linker that links the launcher: the toolchain's own CMAKE_LINKER,
# link.exe for MSVC and lld-link for clang-cl, as for every other SDK target.
# A bash step finds Git's coreutils `link` on PATH (Git\usr\bin), which takes
# the same name; that or any other program fails here, at configure time,
# instead of at link time.
macro(neura_windows_launcher_check_linker)
    file(TO_CMAKE_PATH "${CMAKE_LINKER}" neura_launcher_linker)
    string(TOLOWER "${neura_launcher_linker}" neura_launcher_linker_lower)
    set(neura_launcher_linker_problem)
    if(neura_launcher_linker_lower MATCHES "/git/(usr/)?bin/")
        set(neura_launcher_linker_problem "it is Git's coreutils link, not a COFF linker")
    elseif(neura_launcher_linker STREQUAL "" OR NOT EXISTS "${neura_launcher_linker}")
        set(neura_launcher_linker_problem "it does not exist")
    else()
        execute_process(COMMAND "${neura_launcher_linker}" /?
            RESULT_VARIABLE neura_launcher_linker_status OUTPUT_VARIABLE neura_launcher_linker_output
            ERROR_VARIABLE neura_launcher_linker_output TIMEOUT 60)
        if(NOT neura_launcher_linker_output MATCHES "Microsoft \\(R\\) Incremental Linker|LLVM Linker|lld-link")
            set(neura_launcher_linker_problem "`/?` does not identify it as link.exe or lld-link")
        endif()
    endif()
    if(neura_launcher_linker_problem)
        message(FATAL_ERROR "The PE launcher needs a COFF linker, but CMAKE_LINKER is "
            "'${CMAKE_LINKER}': ${neura_launcher_linker_problem}. Configure from a Visual Studio "
            "developer environment, or pass -DCMAKE_LINKER=<link.exe or lld-link.exe>.")
    endif()
    message(STATUS "PE launcher linker: ${CMAKE_LINKER}")
endmacro()

macro(neura_windows_launcher_target)
    neura_windows_launcher_check_linker()
    add_executable(neura_launcher main.cpp)
    target_compile_definitions(neura_launcher PRIVATE
        NEURA_LAUNCHER_TRIPLE="${neura_launcher_triple}" NEURA_LAUNCHER_FLAVOR=0)
    target_include_directories(neura_launcher PRIVATE "${PROJECT_BINARY_DIR}/generated")
    # The SDK reads the descriptor from the file, so keep it even with /OPT:REF.
    target_link_options(neura_launcher PRIVATE /INCLUDE:neura_launcher_descriptor)
    # The runner links the NVM and its libffi archive without the product DLLs.
    target_link_libraries(neura_launcher PRIVATE neura_runner)
    set_target_properties(neura_launcher PROPERTIES OUTPUT_NAME neura-launcher
        RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/${neura_launcher_directory}")
    neura_target_defaults(neura_launcher)
    install(TARGETS neura_launcher RUNTIME DESTINATION "${neura_launcher_directory}" COMPONENT sdk)
endmacro()

macro(neura_windows_launcher_tests)
    get_filename_component(neura_launcher_linker_dir "${CMAKE_LINKER}" DIRECTORY)
    # dumpbin is Visual C++'s; under clang-cl CMAKE_LINKER is in the LLVM tools.
    find_program(NEURA_DUMPBIN dumpbin HINTS "$ENV{VCToolsInstallDir}/bin/Hostx64/x64" "${neura_launcher_linker_dir}" REQUIRED)
    set(neura_launcher_test_prefix "${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix")
    foreach(neura_launcher_suite IN ITEMS deploy unicode inspect-replay policy corrupt dependencies identity no-toolchain)
        set(neura_launcher_test_args)
        if(neura_launcher_suite STREQUAL "dependencies")
            list(APPEND neura_launcher_test_args --dumpbin "${NEURA_DUMPBIN}")
        endif()
        add_test(NAME native-pe-${neura_launcher_suite} COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/native/windows-executable.py" ${neura_launcher_suite}
            "${neura_launcher_test_prefix}/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "${neura_launcher_test_prefix}/${neura_launcher_directory}/$<TARGET_FILE_NAME:neura_launcher>"
            "${CMAKE_CURRENT_SOURCE_DIR}"
            "${CMAKE_CURRENT_BINARY_DIR}/native-pe-${neura_launcher_suite}"
            ${neura_launcher_test_args})
        set_tests_properties(native-pe-${neura_launcher_suite} PROPERTIES FIXTURES_REQUIRED stdlib)
    endforeach()
    unset(neura_launcher_linker_dir)
    unset(neura_launcher_test_prefix)
    unset(neura_launcher_test_args)
endmacro()
