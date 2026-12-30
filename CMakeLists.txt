cmake_minimum_required(VERSION 3.20)

# Neura's static libraries name each other, so one can reach a link line more
# than once. Apple's linker warns about each repeat ("ignoring duplicate
# libraries"), and the release build fails on a warning. From CMake 3.29 this
# policy removes the repeats on the platforms whose linkers do not need them.
if(POLICY CMP0156)
    cmake_policy(SET CMP0156 NEW)
endif()

# The version of the tool and the standard library has one source: VERSION.
# stdlib/std/core/version.nra must agree, which the version-consistency test
# checks.
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" NEURA_VERSION_CORE LIMIT_COUNT 1)
if(NOT NEURA_VERSION_CORE MATCHES "^(0|[1-9][0-9]*)\\.(0|[1-9][0-9]*)\\.(0|[1-9][0-9]*)$")
    message(FATAL_ERROR "VERSION must hold MAJOR.MINOR.PATCH, not '${NEURA_VERSION_CORE}'")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION")

# A local build reports a "dev" prerelease. Only a release build passes an
# empty prerelease or a release candidate such as rc.1.
set(NEURA_VERSION_PRERELEASE "dev" CACHE STRING "Prerelease label of the version: empty for a release, else dev, rc.N, ...")
set(NEURA_BUILD_COMMIT "unknown" CACHE STRING "Commit that `neura --version` reports")
if(NOT NEURA_VERSION_PRERELEASE MATCHES "^[0-9A-Za-z.-]*$")
    message(FATAL_ERROR "NEURA_VERSION_PRERELEASE may hold only letters, digits, '.' and '-'")
endif()
if(NOT NEURA_BUILD_COMMIT MATCHES "^[0-9A-Za-z._-]+$")
    message(FATAL_ERROR "NEURA_BUILD_COMMIT may hold only letters, digits, '.', '_' and '-'")
endif()
if(NEURA_VERSION_PRERELEASE STREQUAL "")
    set(NEURA_VERSION_FULL "${NEURA_VERSION_CORE}")
else()
    set(NEURA_VERSION_FULL "${NEURA_VERSION_CORE}-${NEURA_VERSION_PRERELEASE}")
endif()

project(Neura VERSION ${NEURA_VERSION_CORE} LANGUAGES CXX C)
if(WIN32)
    # The native Windows build: toolchain, settings, product layout and the
    # hook points of the gated areas (docs/design/Windows030.md).
    include(cmake/NeuraWindows.cmake)
endif()

option(NEURA_WASM_RUNTIME "Build only the browser's wasm32 runtime" OFF)
if(NEURA_WASM_RUNTIME)
    if(NOT EMSCRIPTEN OR NOT CMAKE_SIZEOF_VOID_P EQUAL 4)
        message(FATAL_ERROR "NEURA_WASM_RUNTIME requires the pinned wasm32 Emscripten toolchain")
    endif()
    find_package(Python3 3.11 REQUIRED COMPONENTS Interpreter)
    get_filename_component(neura_emscripten_dir "${CMAKE_C_COMPILER}" DIRECTORY)
    get_filename_component(neura_emsdk_dir "${neura_emscripten_dir}/../.." ABSOLUTE)
    execute_process(COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check-emsdk.py" "${neura_emsdk_dir}"
        COMMAND_ERROR_IS_FATAL ANY)
    add_compile_options($<$<COMPILE_LANGUAGE:CXX>:-fwasm-exceptions> -ffp-contract=off)
endif()

# The host target triple names launchers and release archives.
string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" neura_host_arch)
if(neura_host_arch MATCHES "^(x86_64|amd64)$")
    set(neura_host_arch x86_64)
elseif(neura_host_arch MATCHES "^(aarch64|arm64)$")
    set(neura_host_arch aarch64)
elseif(neura_host_arch MATCHES "^i[3-6]86$")
    set(neura_host_arch i386)
elseif(neura_host_arch MATCHES "^arm")
    set(neura_host_arch arm)
elseif(NOT neura_host_arch STREQUAL "riscv64")
    set(neura_host_arch unknown)
endif()
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(NEURA_HOST_TRIPLE "${neura_host_arch}-linux-gnu")
elseif(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
    set(NEURA_HOST_TRIPLE "${neura_host_arch}-apple-darwin")
elseif(WIN32)
    set(NEURA_HOST_TRIPLE "${neura_host_arch}-windows-msvc")
else()
    set(NEURA_HOST_TRIPLE "${neura_host_arch}-unknown")
endif()
configure_file(src/cli/version.hpp.in "${CMAKE_CURRENT_BINARY_DIR}/generated/neura/version.hpp" @ONLY)

# With AddressSanitizer, tell it which part of a list buffer holds elements
# (docs/design/MemorySafety031.md, gap 6). Only the heap marks it. Machine
# code can append without the heap, but not in an AddressSanitizer build
# (Heap::native_allocation()), so every tier can run. Off by default and in
# every release build.
option(NEURA_HEAP_ANNOTATE_LISTS "Mark the spare capacity of NVM list buffers as unaddressable under AddressSanitizer" OFF)
if(NEURA_HEAP_ANNOTATE_LISTS)
    add_compile_definitions(NEURA_HEAP_ANNOTATE_LISTS=1)
endif()

# Under AddressSanitizer the NVM heap (src/nvm/heap.hpp) takes every entry
# from operator new, so that the sanitizer checks each one. This option
# keeps its size-class pool instead, to check the pool's own code; it has no
# effect in a build without the sanitizer. Every target that includes the
# heap must see the same setting, so it applies to the whole build.
option(NEURA_HEAP_POOL_UNDER_SANITIZERS "Keep the NVM heap's size-class pool under AddressSanitizer" OFF)
if(NEURA_HEAP_POOL_UNDER_SANITIZERS)
    if(NEURA_HEAP_ANNOTATE_LISTS)
        message(FATAL_ERROR "NEURA_HEAP_ANNOTATE_LISTS and NEURA_HEAP_POOL_UNDER_SANITIZERS are not tested together: "
            "the pool marks its free blocks itself")
    endif()
    add_compile_definitions(NEURA_HEAP_POOL_UNDER_SANITIZERS=1)
endif()

# The SDK: the compiler, the decompiler, the editor tools, the standard
# library and the native launchers (docs/design/Products030.md). Without it
# the build defines only the execution core, the `core` install component,
# so nothing in the core can depend on compiler code, and libclang's loader
# is not built.
option(NEURA_SDK "Build the SDK tools as well as the execution core" ON)

# Every library is position independent, so that its objects can go into the
# shared libraries of the tools. Calls within a translation unit stay direct
# and inlinable (no semantic interposition), and thread-local variables use
# the initial-exec model, valid because the shared libraries are always
# loaded at program start, never with dlopen. The browser runtime (Emscripten)
# links statically and takes neither.
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
if(NOT EMSCRIPTEN AND NOT MSVC AND (CMAKE_C_COMPILER_ID STREQUAL "GNU" OR (CMAKE_C_COMPILER_ID MATCHES "Clang" AND NOT APPLE)))
    add_compile_options(-fno-semantic-interposition -ftls-model=initial-exec)
endif()
# The server host and its tests use std::jthread and std::stop_token, which
# the libc++ of Xcode 16 still marks experimental. -fexperimental-library
# enables them there and links libc++'s static libc++experimental.a, so the
# tools need no other system library.
if(APPLE AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    include(CheckCXXSourceCompiles)
    set(CMAKE_REQUIRED_FLAGS "-std=c++20")
    check_cxx_source_compiles("#include <thread>\nint main() { std::jthread t([] {}); return 0; }" NEURA_HAS_JTHREAD)
    unset(CMAKE_REQUIRED_FLAGS)
    if(NOT NEURA_HAS_JTHREAD)
        add_compile_options($<$<COMPILE_LANGUAGE:CXX>:-fexperimental-library>)
        add_link_options($<$<LINK_LANGUAGE:CXX>:-fexperimental-library>)
    endif()
endif()

function(neura_target_defaults target)
    target_compile_features(${target} PUBLIC cxx_std_20)
    set_target_properties(${target} PROPERTIES CXX_EXTENSIONS OFF)
    if(MSVC)
        # Not for the resource compiler, which takes no such options.
        target_compile_options(${target} PRIVATE "$<$<COMPILE_LANGUAGE:C,CXX>:${NEURA_WINDOWS_WARNINGS}>")
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if(WIN32)
        neura_windows_embed_resources(${target})
    endif()
endfunction()

# A build with AddressSanitizer and UndefinedBehaviorSanitizer, whose runtimes check inside a confined worker what
# its system call filter does not let them check. Only GCC's runtimes are shared libraries by default, behind which
# the replacements of confined_sanitizer.c find the functions they stand for.
set(NEURA_CONFINED_SANITIZER OFF)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU"
        AND CMAKE_CXX_FLAGS MATCHES "-fsanitize=([^ ]*,)?address" AND CMAKE_CXX_FLAGS MATCHES "-fsanitize=([^ ]*,)?undefined")
    set(NEURA_CONFINED_SANITIZER ON)
endif()
function(neura_confined_sanitizer target)
    if(NOT NEURA_CONFINED_SANITIZER)
        message(FATAL_ERROR "${target}: confined_sanitizer.c belongs to a build with GCC, AddressSanitizer and UndefinedBehaviorSanitizer only")
    endif()
    target_sources(${target} PRIVATE "${PROJECT_SOURCE_DIR}/src/server/confined_sanitizer.c")
    target_link_libraries(${target} PRIVATE ${CMAKE_DL_LIBS})
endfunction()

# The NVR image format: the model shared by the writer and the loader.
add_library(neura_nvr STATIC
    src/nvr/loader.cpp
    src/nvr/names.cpp
    src/nvr/records.cpp
    src/nvr/writer.cpp
)
target_include_directories(neura_nvr PUBLIC src)
neura_target_defaults(neura_nvr)

# --- Kernels (docs/runtime/Kernels.md) ---------------------------------------
# Deterministic, pure C functions that the runtime will call in place of
# standard library code. They call no libm function (scripts/check-kernels.sh
# checks the archive), so they add nothing to the release binaries' libc,
# libm, and loader dependencies. Floating point keeps strict binary64
# semantics: no contraction into fused multiply-add, no fast-math, and no
# host-specific instruction selection. The image format links it, so the
# loader checks an image's KERN table against the kernel table and the NVM
# (neura_nvm and neura_nvm_static, hence every launcher) runs kernel exits;
# the compiler checks kernel bindings against the same table.
add_library(neura_kernels STATIC
    src/kernels/neura_digest.c
    src/kernels/neura_encoding.c
    src/kernels/neura_hash.c
    src/kernels/neura_integer_text.c
    src/kernels/neura_kernel.c
    src/kernels/neura_math.c
    src/kernels/neura_sort.c
    src/kernels/neura_text.c
)
target_include_directories(neura_kernels PUBLIC src/kernels)
set_target_properties(neura_kernels PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
    POSITION_INDEPENDENT_CODE ON)
if(MSVC)
    target_compile_options(neura_kernels PRIVATE /W4 /WX /fp:strict)
else()
    target_compile_options(neura_kernels PRIVATE
        -ffp-contract=off -fno-math-errno
        -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Werror)
endif()
target_link_libraries(neura_nvr PUBLIC neura_kernels)

# The neuron circuit library: gadgets for bits, integers, and IEEE floats,
# and block assembly. The converter emits graphs with it and the lift
# library regenerates them with it, so it depends only on the image format.
add_library(neura_circuit STATIC
    src/circuit/block_synth.cpp
    src/circuit/circuit.cpp
    src/circuit/float_circuit.cpp
)
target_link_libraries(neura_circuit PUBLIC neura_nvr)
neura_target_defaults(neura_circuit)

# Lifted blocks (docs/runtime/NVM.md, "Execution tiers"): the typed
# expressions behind a block's graph, the structural and overflow proofs that
# make them trustworthy, and their lowering to native 64-bit operations. It
# depends on the circuit library and the image format only, so the runtime
# can use it without compiler code. Float operations are lowered only where
# hardware arithmetic is bit-exact, which rules out contracted multiply-adds.
add_library(neura_lift STATIC
    src/lift/expression.cpp
    src/lift/hints.cpp
    src/lift/lift.cpp
    src/lift/lowered_block.cpp
    src/lift/overflow.cpp
    src/lift/proof.cpp
    src/lift/recognize.cpp
)
target_link_libraries(neura_lift PUBLIC neura_circuit)
if(NOT MSVC)
    target_compile_options(neura_lift PRIVATE -ffp-contract=off)
else()
    # cl does not contract under /fp:precise; clang-cl does unless told not to.
    target_compile_options(neura_lift PRIVATE /fp:precise $<$<CXX_COMPILER_ID:Clang>:/clang:-ffp-contract=off>)
endif()
neura_target_defaults(neura_lift)

# The runtime's sources in the browser. The native test wasm-runtime-compiles reads them too.
set(neura_wasm_nvm_sources
    src/nvm/host.cpp
    src/nvm/layered.cpp
    src/nvm/machine.cpp
    src/nvm/scalar_text.cpp
    src/nvm/scheduler_config.cpp
    src/nvm/tier1.cpp
    src/nvm/block_plan.cpp
    src/nvm/tier2.cpp
)
if(NEURA_WASM_RUNTIME)
    add_library(neura_nvm STATIC ${neura_wasm_nvm_sources})
    target_compile_definitions(neura_nvm PUBLIC NEURA_WASM_RUNTIME)
    target_link_libraries(neura_nvm PUBLIC neura_nvr neura_lift)
    target_link_options(neura_nvm INTERFACE -fwasm-exceptions -sALLOW_MEMORY_GROWTH=1 -sFILESYSTEM=0)
    neura_target_defaults(neura_nvm)

    option(NEURA_WASM_HOST "Link the portable browser NVM and its ES module loader" OFF)
    if(NEURA_WASM_HOST)
        add_executable(neura_wasm src/wasm/entry.cpp)
        set_target_properties(neura_wasm PROPERTIES OUTPUT_NAME nvm SUFFIX .mjs)
        target_link_libraries(neura_wasm PRIVATE neura_nvm)
        set(neura_wasm_exports
            _malloc _free _neura_wasm_interface _neura_wasm_open _neura_wasm_close _neura_wasm_error
            _neura_wasm_advance _neura_wasm_advance_ui _neura_wasm_resume _neura_wasm_respond _neura_wasm_deliver _neura_wasm_clock
            _neura_wasm_reachable _neura_wasm_has_proof _neura_wasm_prove_idle _neura_wasm_last_proof _neura_wasm_tier_stats)
        list(JOIN neura_wasm_exports "','" neura_wasm_exports)
        target_link_options(neura_wasm PRIVATE
            --no-entry -sENVIRONMENT=web,node -sSTACK_SIZE=1048576 -sDYNAMIC_EXECUTION=0
            -sMODULARIZE=1 -sEXPORT_ES6=1
            "-sEXPORTED_FUNCTIONS=['${neura_wasm_exports}']"
            "-sEXPORTED_RUNTIME_METHODS=['HEAPU8','UTF8ToString']")
        neura_target_defaults(neura_wasm)
    endif()

    option(NEURA_WASM_SMOKE "Link the portable runtime into a Node smoke fixture" OFF)
    if(NEURA_WASM_SMOKE)
        add_executable(neura_wasm_smoke tests/wasm/smoke.cpp)
        target_link_libraries(neura_wasm_smoke PRIVATE neura_nvm)
        target_link_options(neura_wasm_smoke PRIVATE
            --no-entry -sENVIRONMENT=node -sSTACK_SIZE=1048576 -sMODULARIZE=1
            "-sEXPORTED_FUNCTIONS=['_malloc','_free','_neura_smoke']"
            "-sEXPORTED_RUNTIME_METHODS=['HEAPU8']")
        neura_target_defaults(neura_wasm_smoke)
    endif()
    return()
endif()

# The platform layer (src/platform, namespace neura::platform): text and path
# conversion, processes, files, consoles, sockets, dynamic libraries, the
# environment and well-known directories, with a POSIX and a Windows
# implementation behind one interface. The runtime, the runner, every tool's
# start and the dispatcher use it.
file(GLOB neura_platform_sources CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/platform/*.cpp")
add_library(neura_platform STATIC ${neura_platform_sources})
target_include_directories(neura_platform PUBLIC src)
if(WIN32)
    target_link_libraries(neura_platform PUBLIC ws2_32 mswsock bcrypt advapi32 shell32 ole32 wer psapi uuid)
else()
    target_link_libraries(neura_platform PUBLIC ${CMAKE_DL_LIBS})
endif()
neura_target_defaults(neura_platform)

set(NEURA_STATIC_LAUNCHER "AUTO" CACHE STRING "Fully static Neura launcher: AUTO, ON, or OFF")
set_property(CACHE NEURA_STATIC_LAUNCHER PROPERTY STRINGS AUTO ON OFF)
if(NOT NEURA_STATIC_LAUNCHER MATCHES "^(AUTO|ON|OFF)$")
    message(FATAL_ERROR "NEURA_STATIC_LAUNCHER must be AUTO, ON, or OFF")
endif()
set(NEURA_HAS_STATIC_LAUNCHER OFF)
if(NEURA_SDK AND CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT NEURA_STATIC_LAUNCHER STREQUAL "OFF")
    find_library(NEURA_STATIC_LIBC NAMES libc.a)
    if(NEURA_STATIC_LIBC)
        set(NEURA_HAS_STATIC_LAUNCHER ON)
    elseif(NEURA_STATIC_LAUNCHER STREQUAL "ON")
        message(FATAL_ERROR "NEURA_STATIC_LAUNCHER needs a static C library")
    endif()
endif()

# The data side of the install lifecycle (docs/Install.md): SHA-256, version
# precedence, and the marker and release metadata formats.
add_library(neura_hash STATIC src/util/sha256.cpp)
neura_target_defaults(neura_hash)

# The Neura Virtual Machine. It depends only on the image format, so a
# runtime-only distribution needs no compiler code.
# Keep code sensitive to the launcher's interop, resolver, TLS or HTTP/2
# switches here. Only these translation units need separate compilations.
set(neura_nvm_sources
    src/nvm/ffi_provider.cpp
    src/nvm/net_provider.cpp
    src/nvm/socket_provider.cpp
    src/nvm/quic_provider.cpp
    src/nvm/tls_provider.cpp
    src/nvm/client_socket.cpp
    src/nvm/http_fetch_provider.cpp
    src/nvm/hpack_provider.cpp
)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    list(APPEND neura_nvm_sources src/nvm/blocking_pool.cpp src/nvm/dns_blocking.cpp)
endif()
set(neura_nvm_common_sources
    src/nvm/driver.cpp
    src/nvm/environment.cpp
    src/nvm/app_provider.cpp
    src/nvm/sql_services.cpp
    src/nvm/secret_services.cpp
    src/nvm/fleet.cpp
    src/nvm/fs_provider.cpp
    src/nvm/graph_device.cpp
    src/nvm/host.cpp
    src/nvm/layered.cpp
    src/nvm/machine.cpp
    src/nvm/handoff_provider.cpp
    src/nvm/ebpf_provider.cpp
    src/nvm/pending_requests.cpp
    src/nvm/parallel_workers.cpp
    src/nvm/mutator_rendezvous.cpp
    src/nvm/parallel_scheduler.cpp
    src/nvm/parallel_trace_v5.cpp
    src/nvm/rendezvous_roots.cpp
    src/nvm/placement.cpp
    src/nvm/providers.cpp
    src/nvm/scalar_text.cpp
    src/nvm/schedule.cpp
    src/nvm/scheduler_config.cpp
    src/nvm/tier1.cpp
    src/nvm/block_plan.cpp
    src/nvm/tier2.cpp
    src/nvm/tier2_unset_check.cpp
    src/nvm/tier3_build.cpp
    src/nvm/tier3_float.cpp
    src/nvm/tier3_inline.cpp
    src/nvm/tier3_interp.cpp
    src/nvm/tier3_chunk.cpp
    src/nvm/tier3_rotate.cpp
    src/nvm/tier3_licm.cpp
    src/nvm/tier3_passes.cpp
    src/nvm/tier3_range.cpp
    src/nvm/tier3_verify.cpp
    src/nvm/trace.cpp
    src/nvm/trace_file.cpp
    # The native code generator of tier 2 (docs/runtime/NVM.md, "Native
    # compilation"): part of the runtime, with no dependency of its own.
    src/jit/aarch64.cpp
    src/jit/compiler.cpp
    src/jit/jit.cpp
    src/jit/mir_check.cpp
    src/jit/regalloc.cpp
    src/jit/tier3_emit.cpp
    src/jit/tier3_lower.cpp
    src/jit/tier3_profile.cpp
    src/jit/x64.cpp
    src/jit/x86_64.cpp
)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_package(Threads REQUIRED)
endif()
if(NEURA_HAS_STATIC_LAUNCHER)
    # Embed the same objects in both archives. Neither archive links the
    # other, so the static launcher never inherits libffi or OpenSSL.
    add_library(neura_nvm_common OBJECT ${neura_nvm_common_sources})
    target_link_libraries(neura_nvm_common PRIVATE neura_nvr neura_lift neura_platform neura_hash Threads::Threads)
    neura_target_defaults(neura_nvm_common)
    list(APPEND neura_nvm_sources $<TARGET_OBJECTS:neura_nvm_common>)
else()
    list(APPEND neura_nvm_sources ${neura_nvm_common_sources})
endif()
add_library(neura_nvm STATIC ${neura_nvm_sources})
target_link_libraries(neura_nvm PUBLIC neura_nvr neura_lift neura_platform neura_hash)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_libraries(neura_nvm PRIVATE Threads::Threads)
endif()
if(MSVC)
    # Float semantics stated, as for neura_lift: tier 3 folds and evaluates
    # floats, and its results must match the other tiers bit for bit.
    target_compile_options(neura_nvm PRIVATE /fp:precise $<$<CXX_COMPILER_ID:Clang>:/clang:-ffp-contract=off>)
endif()
# Std.DynamicForeign calls native functions through libffi and loads
# libraries with the platform loader.
#
# A release archive must run on machines that have neither a C++ runtime as
# new as the build's nor libffi installed. With NEURA_PORTABLE_RELEASE the
# programs that link the NVM carry libffi, and neura carries the C++ runtime,
# as the default launcher always does. They then need only the C library and
# the loader from their host.
option(NEURA_PORTABLE_RELEASE "Link libffi and the C++ runtime into neura statically, for release archives" OFF)
# On Windows every binary has the static C runtime in any build (W05); a
# release build also refuses a libffi DLL and is reproducible
# (cmake/NeuraWindows.cmake).
if(WIN32)
    neura_windows_link_libffi(neura_nvm)
else()
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(LIBFFI REQUIRED IMPORTED_TARGET libffi)
    if(NEURA_PORTABLE_RELEASE)
        find_library(NEURA_PORTABLE_LIBFFI NAMES libffi.a HINTS ${LIBFFI_LIBRARY_DIRS} REQUIRED)
        target_include_directories(neura_nvm PRIVATE ${LIBFFI_INCLUDE_DIRS})
        target_link_libraries(neura_nvm PRIVATE "${NEURA_PORTABLE_LIBFFI}" ${CMAKE_DL_LIBS})
    else()
        target_link_libraries(neura_nvm PRIVATE PkgConfig::LIBFFI ${CMAKE_DL_LIBS})
    endif()
endif()
neura_target_defaults(neura_nvm)
if(WIN32)
    # neura.entropy.fill uses the system generator, BCryptGenRandom.
    target_link_libraries(neura_nvm PRIVATE bcrypt)
endif()

set(neura_runner_sources src/runner/runner.cpp src/runner/certified.cpp src/runner/module_services.cpp src/launcher/container.cpp)
if(NEURA_HAS_STATIC_LAUNCHER)
    add_library(neura_runner_common OBJECT ${neura_runner_sources})
    target_link_libraries(neura_runner_common PRIVATE neura_nvm neura_platform neura_hash)
    neura_target_defaults(neura_runner_common)
    set(neura_runner_sources $<TARGET_OBJECTS:neura_runner_common>)
endif()
add_library(neura_runner STATIC ${neura_runner_sources})
target_link_libraries(neura_runner PUBLIC neura_nvm neura_platform PRIVATE neura_hash)
neura_target_defaults(neura_runner)

if(NOT NEURA_SDK)
    # The launchers belong to the SDK's native packaging.
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(neura_launcher_triple "${NEURA_HOST_TRIPLE}")
    set(neura_launcher_directory "lib/neura/launchers/${neura_launcher_triple}")
    find_library(NEURA_STATIC_LIBFFI NAMES libffi.a HINTS ${LIBFFI_LIBRARY_DIRS} REQUIRED)
    function(neura_add_launcher target name flavor)
        add_executable(${target} src/launcher/main.cpp)
        target_compile_definitions(${target} PRIVATE
            NEURA_LAUNCHER_TRIPLE="${neura_launcher_triple}" NEURA_LAUNCHER_FLAVOR=${flavor})
        target_include_directories(${target} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
        target_link_options(${target} PRIVATE -s)
        set_target_properties(${target} PROPERTIES OUTPUT_NAME "${name}"
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/${neura_launcher_directory}")
        neura_target_defaults(${target})
        install(TARGETS ${target} RUNTIME DESTINATION "${neura_launcher_directory}" COMPONENT sdk)
    endfunction()
    neura_add_launcher(neura_launcher neura-launcher 0)
    target_link_libraries(neura_launcher PRIVATE neura_runner neura_nvm "${NEURA_STATIC_LIBFFI}")
    target_link_options(neura_launcher PRIVATE -static-libstdc++ -static-libgcc)

    if(NEURA_HAS_STATIC_LAUNCHER)
        add_library(neura_nvm_static STATIC ${neura_nvm_sources})
        target_link_libraries(neura_nvm_static PUBLIC neura_nvr neura_lift neura_platform)
        target_link_libraries(neura_nvm_static PRIVATE Threads::Threads neura_hash)
        # A static program cannot use the C library's resolver portably,
        # so this launcher takes numeric addresses and "localhost" only.
        target_compile_definitions(neura_nvm_static PRIVATE NEURA_NO_NATIVE_INTEROP NEURA_NUMERIC_ADDRESSES_ONLY)
        neura_target_defaults(neura_nvm_static)

        add_library(neura_runner_static STATIC ${neura_runner_sources})
        target_link_libraries(neura_runner_static PUBLIC neura_nvm_static PRIVATE neura_hash)
        neura_target_defaults(neura_runner_static)

        neura_add_launcher(neura_launcher_static neura-launcher-static 1)
        target_link_libraries(neura_launcher_static PRIVATE neura_runner_static)
        target_link_options(neura_launcher_static PRIVATE -static)
    endif()
elseif(NEURA_STATIC_LAUNCHER STREQUAL "ON")
    message(FATAL_ERROR "NEURA_STATIC_LAUNCHER requires Linux")
elseif(WIN32)
    neura_windows_hook(launchers)
endif()

set(NEURA_GPU "AUTO" CACHE STRING "GPU graph execution: AUTO, ON, or OFF")
set_property(CACHE NEURA_GPU PROPERTY STRINGS AUTO ON OFF)
if(NOT NEURA_GPU MATCHES "^(AUTO|ON|OFF)$")
    message(FATAL_ERROR "NEURA_GPU must be AUTO, ON, or OFF")
endif()
set(NEURA_HAS_GPU OFF)
if(NEURA_GPU STREQUAL "AUTO" AND APPLE)
    message(STATUS "GPU graph execution disabled: Apple platforms are outside the Vulkan backend")
elseif(NOT NEURA_GPU STREQUAL "OFF")
    if(WIN32)
        # The Vulkan SDK's installer sets VULKAN_SDK; vcpkg's vulkan-headers
        # and glslang (the gpu feature of vcpkg.json) are on its search paths.
        find_path(NEURA_VULKAN_INCLUDE_DIR vulkan/vulkan.h HINTS "$ENV{VULKAN_SDK}/Include")
        find_program(NEURA_GLSLANG glslangValidator HINTS "$ENV{VULKAN_SDK}/Bin")
    else()
        find_path(NEURA_VULKAN_INCLUDE_DIR vulkan/vulkan.h)
        find_program(NEURA_GLSLANG glslangValidator)
    endif()
    if(NEURA_VULKAN_INCLUDE_DIR AND NEURA_GLSLANG)
        set(NEURA_HAS_GPU ON)
    else()
        set(missing)
        if(NOT NEURA_VULKAN_INCLUDE_DIR)
            list(APPEND missing "Vulkan headers")
        endif()
        if(NOT NEURA_GLSLANG)
            list(APPEND missing "glslangValidator")
        endif()
        list(JOIN missing ", " missing)
        if(NEURA_GPU STREQUAL "ON")
            message(FATAL_ERROR "GPU graph execution needs ${missing}")
        endif()
        message(STATUS "GPU graph execution disabled: missing ${missing}")
    endif()
endif()

if(NEURA_HAS_GPU)
    set(graph_shader "${CMAKE_CURRENT_BINARY_DIR}/generated/graph_eval.spv.inc")
    add_custom_command(OUTPUT "${graph_shader}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/generated"
        COMMAND "${NEURA_GLSLANG}" -V --target-env vulkan1.0 -x -o "${graph_shader}"
            "${CMAKE_CURRENT_SOURCE_DIR}/src/gpu/graph_eval.comp"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/gpu/graph_eval.comp"
        VERBATIM)
    add_library(neura_gpu STATIC
        src/gpu/calibrate.cpp
        src/gpu/context.cpp
        src/gpu/device.cpp
        src/gpu/vulkan_api.cpp
        "${graph_shader}"
    )
    target_link_libraries(neura_gpu PUBLIC neura_nvm PRIVATE ${CMAKE_DL_LIBS})
    target_include_directories(neura_gpu PRIVATE "${NEURA_VULKAN_INCLUDE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/generated")
    target_compile_definitions(neura_gpu PRIVATE VK_NO_PROTOTYPES)
    neura_target_defaults(neura_gpu)
endif()

add_library(neura_migration_files STATIC src/sql/migration_files.cpp)
target_include_directories(neura_migration_files PUBLIC src)
target_link_libraries(neura_migration_files PRIVATE neura_hash neura_platform)
neura_target_defaults(neura_migration_files)

add_library(neura_lifecycle STATIC src/cli/install_layout.cpp)
target_link_libraries(neura_lifecycle PUBLIC neura_hash)
target_include_directories(neura_lifecycle PUBLIC src)
neura_target_defaults(neura_lifecycle)

if(NEURA_SDK)
add_library(neura_compiler STATIC
    # Start the longest compilation early on generators that follow source order.
    src/neura-ir/lowering.cpp
    src/c-import/c_import.cpp
    src/cli/diagnostic_render.cpp
    src/cli/source_loader.cpp
    src/cli/source_docs.cpp
    src/lexer/island.cpp
    src/lexer/lexer.cpp
    src/parser/css_stylesheet.cpp
    src/parser/html_template.cpp
    src/parser/parser.cpp
    src/neura-ir/reference/evaluator.cpp
    src/neura-ir/reference/float_reference.cpp
    src/neura-ir/sql_island.cpp
    src/neura-ir/derive_json.cpp
    src/neura-ir/endpoints.cpp
    src/neura-ir/ir_print.cpp
    src/neura-ir/integer.cpp
    src/neura-ir/float.cpp
    src/neura-ir/equality_sites.cpp
    src/neura-ir/control_flow.cpp
    src/neura-ir/lifetime.cpp
    src/neura-ir/ownership.cpp
    src/neura-ir/escape_walk.cpp
    src/neura-ir/init_safety.cpp
    src/neura-ir/scoped_resources.cpp
    src/neura-ir/event_guard.cpp
    src/neura-ir/specialize.cpp
    src/neura-ir/legacy_optional.cpp
    src/neura-ir/optional_layout.cpp
    src/neura-ir/type_of.cpp
    src/neura-ir/reflect.cpp
    src/neura-ir/containment.cpp
    src/neura-ir/inline_limit.cpp
    src/neura-ir/value_layout.cpp
    src/neura-ir/value_record.cpp
    src/neura-ir/storage.cpp
    src/neura-ir/static_initialization.cpp
    src/neura-ir/initialization_order.cpp
    src/neura-ir/task_analysis.cpp
    src/neura-ir/module_contract.cpp
    src/neura-ir/module_dispatch.cpp
    src/neura-ir/purity.cpp
    src/neura-ir/dispatch.cpp
    src/neura-ir/frozen.cpp
    src/neura-ir/monitors.cpp
    src/neura-ir/kernel_signature.cpp
    src/neura-ir/verifier.cpp
    src/neura-ir/visibility.cpp
    src/neura-ir/nir_format.cpp
    src/neura-ir/law_core.cpp
    src/neura-ir/law_program.cpp
    src/neura-ir/independent.cpp
    src/neura-ir/attributes.cpp
    src/neura-ir/tags.cpp
    src/neura-ir/linker.cpp
    src/neura-ir/reference_initialization.cpp
    src/neura-ir/definite_assignment.cpp
    src/neura-ir/presence.cpp
    src/neura-ir/reference_storage.cpp
    src/ir-optimization/analysis.cpp
    src/ir-optimization/effects.cpp
    src/ir-optimization/nil_proof.cpp
    src/ir-optimization/analysis_cache.cpp
    src/ir-optimization/format_fields.cpp
    src/ir-optimization/standard_sorts.cpp
    src/ir-optimization/inlining.cpp
    src/ir-optimization/integer_folding.cpp
    src/ir-optimization/locals.cpp
    src/ir-optimization/optimizer.cpp
    src/ir-optimization/passes.cpp
    src/ir-optimization/value_passes.cpp
    src/backend/converter.cpp
    src/util/source_map.cpp
    src/util/work_counts.cpp
    src/tooling/analysis.cpp
    src/tooling/lsp.cpp
    src/tooling/formatter.cpp
    src/tooling/test_protocol.cpp
    src/tooling/refactor.cpp
    src/tooling/coverage.cpp
)
target_include_directories(neura_compiler PUBLIC src)
target_include_directories(neura_compiler PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_link_libraries(neura_compiler PUBLIC neura_circuit neura_lift neura_nvr PRIVATE neura_libclang neura_hash neura_project neura_migration_files)
if(WIN32)
    target_link_libraries(neura_compiler PUBLIC neura_platform)
endif()
neura_target_defaults(neura_compiler)
# Cache frequently parsed standard headers, not project headers: editing a
# compiler declaration must not invalidate every translation unit. Leave
# compiler launchers (e.g. ccache) in charge of their own caching policy.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU"
        AND NOT CMAKE_CXX_COMPILER_LAUNCHER)
    target_precompile_headers(neura_compiler PRIVATE
        <algorithm> <array> <charconv> <functional> <map> <memory>
        <optional> <set> <string> <string_view> <utility> <vector>)
endif()

# The decompiler reads images through the shared loader and lifts their
# graphs with the lift library, which regenerates them with the converter's
# circuit library.
add_library(neura_decompiler STATIC
    src/decompiler/assembly.cpp
    src/decompiler/decompile.cpp
    src/decompiler/lifter.cpp
)
target_link_libraries(neura_decompiler PUBLIC neura_lift neura_compiler neura_nvm)
neura_target_defaults(neura_decompiler)

# `neura explain` prints the pages in docs/diagnostics, embedded here so that
# the binary needs no documentation files at run time.
file(GLOB neura_diagnostic_pages CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/docs/diagnostics/E*.md"
    "${CMAKE_CURRENT_SOURCE_DIR}/docs/diagnostics/W*.md")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${neura_diagnostic_pages})
set(neura_diagnostic_pages_inc "")
foreach(page IN LISTS neura_diagnostic_pages)
    get_filename_component(code "${page}" NAME_WE)
    file(READ "${page}" text)
    string(APPEND neura_diagnostic_pages_inc "{\"${code}\", R\"neura_page(${text})neura_page\"sv},\n")
endforeach()
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/generated/neura/diagnostic_pages.inc"
    CONTENT "${neura_diagnostic_pages_inc}" @ONLY)
endif()

add_library(neura_server_worker_wire STATIC EXCLUDE_FROM_ALL src/server/worker_wire.cpp)
target_include_directories(neura_server_worker_wire PUBLIC src)
neura_target_defaults(neura_server_worker_wire)

if(UNIX AND NOT EMSCRIPTEN)
    add_library(neura_server_http STATIC EXCLUDE_FROM_ALL
        src/server/http_wire.cpp
        src/server/http_connection.cpp
        src/server/http_tcp.cpp)
    target_include_directories(neura_server_http PUBLIC src)
    neura_target_defaults(neura_server_http)

    # http_reactor.cpp is empty outside Linux.
    add_library(neura_server_listeners STATIC EXCLUDE_FROM_ALL src/server/http_listener.cpp src/server/http_reactor.cpp
        src/server/request_stack.cpp)
    target_include_directories(neura_server_listeners PUBLIC src)
    target_link_libraries(neura_server_listeners PRIVATE neura_server_http)
    neura_target_defaults(neura_server_listeners)
elseif(WIN32)
    neura_windows_hook(server_libraries)
endif()

option(NEURA_ENABLE_SERVER_TLS "Build the OpenSSL 4.1 TLS transports" OFF)
if(NEURA_ENABLE_SERVER_TLS AND WIN32)
    # Std.Net.Tls and DoQ use the Winsock provider; the separate HTTP
    # listener has its own platform feature gate.
    set(OPENSSL_USE_STATIC_LIBS TRUE)
    find_package(OpenSSL 4.1 REQUIRED COMPONENTS SSL Crypto)
    if(NOT OPENSSL_VERSION MATCHES "^4\\.1\\.")
        message(FATAL_ERROR "The Neura TLS provider requires OpenSSL 4.1")
    endif()
    target_compile_definitions(neura_nvm PRIVATE NEURA_NVM_TLS)
    target_link_libraries(neura_nvm PRIVATE OpenSSL::SSL OpenSSL::Crypto)
    # The server listeners' TLS adapter and neura_openssl
    # (cmake/windows/server-components.cmake).
    neura_windows_required_hook(server_tls server-components.cmake)
elseif(NEURA_ENABLE_SERVER_TLS)
    if(NOT UNIX OR EMSCRIPTEN)
        message(FATAL_ERROR "The Neura server TLS transport requires POSIX sockets")
    endif()

    function(neura_configure_server_tls)
        set(OPENSSL_USE_STATIC_LIBS TRUE)
        find_package(OpenSSL 4.1 REQUIRED COMPONENTS SSL Crypto)
        if(NOT OPENSSL_VERSION MATCHES "^4\\.1\\." OR NOT OPENSSL_SSL_LIBRARY MATCHES "\\.a$"
           OR NOT OPENSSL_CRYPTO_LIBRARY MATCHES "\\.a$")
            message(FATAL_ERROR "The Neura server TLS transport requires OpenSSL 4.1 static archives")
        endif()
        # The OpenSSL found above, with its headers as an ordinary include
        # directory (-I): the imported OpenSSL::SSL would give -isystem, which
        # CPATH and the compiler's own directories can precede, so another
        # OpenSSL on the search path (Homebrew's, in /usr/local/include on
        # Intel macOS) was compiled against while the pinned one was linked.
        find_package(Threads REQUIRED)
        add_library(neura_openssl INTERFACE)
        target_include_directories(neura_openssl INTERFACE "${OPENSSL_INCLUDE_DIR}")
        target_link_libraries(neura_openssl INTERFACE "${OPENSSL_SSL_LIBRARY}" "${OPENSSL_CRYPTO_LIBRARY}"
            Threads::Threads ${CMAKE_DL_LIBS})

        add_library(neura_server_tls STATIC src/server/http_tls.cpp)
        target_include_directories(neura_server_tls PUBLIC src)
        target_link_libraries(neura_server_tls PRIVATE neura_server_http neura_openssl)
        neura_target_defaults(neura_server_tls)
        target_compile_definitions(neura_server_listeners PRIVATE NEURA_SERVER_TLS_ENABLED)
        # TLS client and server streams of the standard providers
        # (src/nvm/tls_provider.cpp); without this build option they answer
        # Unsupported.
        target_compile_definitions(neura_nvm PRIVATE NEURA_NVM_TLS)
        target_link_libraries(neura_nvm PRIVATE neura_openssl)
        target_link_libraries(neura_server_listeners PRIVATE neura_server_tls)
        # The test of this transport (server-http-tls) is registered after
        # include(CTest), with the other server tests: BUILD_TESTING is not
        # defined yet here.
    endfunction()

    neura_configure_server_tls()
endif()

# The SQL providers of Std.Data.Sql (docs/runtime/Sql.md): pools, sessions and
# migrations, used by neura-server-host and by `neura run`/`neura test`
# --sql-pool. SQLite is compiled in from the amalgamation that
# packaging/server-components.lock.toml pins: from NEURA_SQLITE_AMALGAMATION
# when it names the archive, otherwise downloaded at configure time; either
# way its SHA-256 must match the lock. PostgreSQL needs a static libpq 18.7
# and the static OpenSSL from the TLS build.
option(NEURA_ENABLE_SQL "Build the SQL providers of Std.Data.Sql (SQLite)" ON)
set(NEURA_SQLITE_AMALGAMATION "" CACHE FILEPATH
    "sqlite-amalgamation-3540100.zip; when empty it is downloaded from the URL of the component lock")
option(NEURA_ENABLE_POSTGRES "Build the PostgreSQL provider of Std.Data.Sql over a static libpq 18.7" OFF)
set(NEURA_LIBPQ_SOURCE "" CACHE PATH "The postgresql-18.7 source tree, for the libpq headers")
set(NEURA_LIBPQ_BUILD "" CACHE PATH "The postgresql-18.7 build tree holding libpq.a, libpgcommon_shlib.a and libpgport_shlib.a")
if(NEURA_ENABLE_SQL AND NOT EMSCRIPTEN)
    set(neura_sqlite_sha256 "0a9c8e34352dad46006aa82836d5383bff9dc6bc9ce5a60553c05aa30e6ad1f9")
    set(neura_sqlite_dir "${CMAKE_CURRENT_BINARY_DIR}/_deps/sqlite")
    set(neura_sqlite_source "${neura_sqlite_dir}/sqlite-amalgamation-3540100/sqlite3.c")
    if(NOT EXISTS "${neura_sqlite_source}")
        set(neura_sqlite_zip "${NEURA_SQLITE_AMALGAMATION}")
        if(neura_sqlite_zip STREQUAL "")
            set(neura_sqlite_zip "${neura_sqlite_dir}/sqlite-amalgamation-3540100.zip")
            message(STATUS "Downloading the SQLite 3.54.1 amalgamation")
            file(DOWNLOAD "https://sqlite.org/2026/sqlite-amalgamation-3540100.zip" "${neura_sqlite_zip}"
                EXPECTED_HASH SHA256=${neura_sqlite_sha256} STATUS neura_sqlite_status TLS_VERIFY ON)
            list(GET neura_sqlite_status 0 neura_sqlite_code)
            if(NOT neura_sqlite_code EQUAL 0)
                message(FATAL_ERROR "Cannot download the SQLite amalgamation (${neura_sqlite_status}). Pass "
                    "-DNEURA_SQLITE_AMALGAMATION=<sqlite-amalgamation-3540100.zip> or -DNEURA_ENABLE_SQL=OFF.")
            endif()
        endif()
        file(SHA256 "${neura_sqlite_zip}" neura_sqlite_actual)
        if(NOT neura_sqlite_actual STREQUAL neura_sqlite_sha256)
            message(FATAL_ERROR "${neura_sqlite_zip} has SHA-256 ${neura_sqlite_actual}; the lock pins ${neura_sqlite_sha256}")
        endif()
        file(ARCHIVE_EXTRACT INPUT "${neura_sqlite_zip}" DESTINATION "${neura_sqlite_dir}")
    endif()
    # Upstream C, compiled without the project's warnings.
    add_library(neura_sqlite3 STATIC "${neura_sqlite_source}")
    target_include_directories(neura_sqlite3 SYSTEM PUBLIC "${neura_sqlite_dir}/sqlite-amalgamation-3540100")
    # SQLITE_TEMP_STORE=3: temporary tables, indexes, sorts and statement
    # journals stay in memory, under the host's bound on SQLite's memory, and
    # no statement writes a temporary file (PRAGMA temp_store is ignored).
    target_compile_definitions(neura_sqlite3 PRIVATE SQLITE_THREADSAFE=1 SQLITE_OMIT_LOAD_EXTENSION SQLITE_DQS=0
        SQLITE_DEFAULT_MEMSTATUS=0 SQLITE_LIKE_DOESNT_MATCH_BLOBS SQLITE_TEMP_STORE=3)
    set_target_properties(neura_sqlite3 PROPERTIES POSITION_INDEPENDENT_CODE ON C_VISIBILITY_PRESET hidden)
    if(NOT MSVC)
        target_compile_options(neura_sqlite3 PRIVATE -w)
    endif()
    find_package(Threads REQUIRED)
    target_link_libraries(neura_sqlite3 PUBLIC Threads::Threads ${CMAKE_DL_LIBS})

    add_library(neura_sql STATIC src/sql/sql_engine.cpp src/sql/sqlite_connection.cpp src/sql/postgres_connection.cpp
        src/sql/migrations.cpp)
    target_include_directories(neura_sql PUBLIC src)
    target_link_libraries(neura_sql PUBLIC neura_nvm neura_lifecycle PRIVATE neura_sqlite3 neura_migration_files)
    target_compile_definitions(neura_sql PUBLIC NEURA_HAS_SQL)
    neura_target_defaults(neura_sql)
    if(NEURA_ENABLE_POSTGRES AND WIN32)
        message(FATAL_ERROR "NEURA_ENABLE_POSTGRES is not available on Windows: the PostgreSQL provider of "
            "Std.Data.Sql is a Windows limit of Neura 0.3.1 (docs/lang/Neura0.3.1.md)")
    elseif(NEURA_ENABLE_POSTGRES)
        if(NOT NEURA_ENABLE_SERVER_TLS)
            message(FATAL_ERROR "NEURA_ENABLE_POSTGRES needs NEURA_ENABLE_SERVER_TLS for static OpenSSL")
        endif()
        if(NOT EXISTS "${NEURA_LIBPQ_SOURCE}/src/interfaces/libpq/libpq-fe.h"
           OR NOT EXISTS "${NEURA_LIBPQ_BUILD}/src/interfaces/libpq/libpq.a")
            message(FATAL_ERROR "NEURA_ENABLE_POSTGRES needs NEURA_LIBPQ_SOURCE (postgresql-18.7) and "
                "NEURA_LIBPQ_BUILD (its build tree with libpq.a)")
        endif()
        # First, like the OpenSSL headers: a libpq elsewhere on the search
        # path is never compiled against.
        target_include_directories(neura_sql BEFORE PRIVATE "${NEURA_LIBPQ_SOURCE}/src/interfaces/libpq"
            "${NEURA_LIBPQ_SOURCE}/src/include")
        target_compile_definitions(neura_sql PRIVATE NEURA_SQL_POSTGRES)
        target_link_libraries(neura_sql PRIVATE "${NEURA_LIBPQ_BUILD}/src/interfaces/libpq/libpq.a"
            "${NEURA_LIBPQ_BUILD}/src/common/libpgcommon_shlib.a" "${NEURA_LIBPQ_BUILD}/src/port/libpgport_shlib.a"
            neura_openssl Threads::Threads)
        # A program that opens an engine pulls libpq in; CMake keeps the
        # OpenSSL archives where another target first named them, often
        # before libpq, so GNU ld also gets them after it.
        if(NOT MSVC AND NOT APPLE)
            target_link_libraries(neura_sql PRIVATE "-Wl,${OPENSSL_SSL_LIBRARY}" "-Wl,${OPENSSL_CRYPTO_LIBRARY}")
        endif()
    endif()
endif()

# HTTP/2 in the server host (docs/design/Backend030.md, "HTTP/2 and decision
# 9"): ALPN h2 on the TLS listeners and h2c with prior knowledge, framed by
# the static nghttp2 the server component lock pins. Off by default; the host
# then speaks HTTP/1.1 only. NEURA_NGHTTP2_ROOT is the install prefix of that
# build; the version must be the locked one, so a system libnghttp2 is never
# linked by accident (NEURA_NGHTTP2_ALLOW_UNPINNED is for comparison builds).
option(NEURA_ENABLE_SERVER_HTTP2 "Build HTTP/2 into the server host with the pinned nghttp2" OFF)
set(NEURA_NGHTTP2_ROOT "" CACHE PATH "Install prefix of the pinned static nghttp2")
option(NEURA_NGHTTP2_ALLOW_UNPINNED "Accept an nghttp2 other than the locked version (never for release)" OFF)
if(NEURA_ENABLE_SERVER_HTTP2 AND WIN32)
    neura_windows_required_hook(server_http2 server-components.cmake)
elseif(NEURA_ENABLE_SERVER_HTTP2)
    if(NOT UNIX OR EMSCRIPTEN)
        message(FATAL_ERROR "The Neura server HTTP/2 transport requires POSIX sockets")
    endif()
    if(NOT NEURA_NGHTTP2_ROOT)
        message(FATAL_ERROR "NEURA_ENABLE_SERVER_HTTP2 needs NEURA_NGHTTP2_ROOT, the install prefix of the "
            "nghttp2 build packaging/server-components.lock.toml pins")
    endif()
    find_path(NEURA_NGHTTP2_INCLUDE_DIR nghttp2/nghttp2.h PATHS "${NEURA_NGHTTP2_ROOT}/include" NO_DEFAULT_PATH)
    find_library(NEURA_NGHTTP2_LIBRARY NAMES libnghttp2.a
        PATHS "${NEURA_NGHTTP2_ROOT}/lib" "${NEURA_NGHTTP2_ROOT}/lib64" NO_DEFAULT_PATH)
    if(NOT NEURA_NGHTTP2_INCLUDE_DIR OR NOT NEURA_NGHTTP2_LIBRARY)
        message(FATAL_ERROR "No static nghttp2 (include/nghttp2/nghttp2.h and lib/libnghttp2.a) under "
            "${NEURA_NGHTTP2_ROOT}")
    endif()
    file(STRINGS "${NEURA_NGHTTP2_INCLUDE_DIR}/nghttp2/nghttp2ver.h" neura_nghttp2_version_line
        REGEX "^#define NGHTTP2_VERSION \"")
    string(REGEX REPLACE "^#define NGHTTP2_VERSION \"([^\"]*)\".*" "\\1" neura_nghttp2_version
        "${neura_nghttp2_version_line}")
    file(READ "${CMAKE_CURRENT_SOURCE_DIR}/packaging/server-components.lock.toml" neura_component_lock)
    string(REGEX MATCH "\\[providers\\.nghttp2\\][^[]*version = \"([^\"]*)\"" neura_nghttp2_entry
        "${neura_component_lock}")
    set(neura_nghttp2_locked "${CMAKE_MATCH_1}")
    if(NOT neura_nghttp2_version STREQUAL neura_nghttp2_locked)
        if(NEURA_NGHTTP2_ALLOW_UNPINNED)
            message(WARNING "nghttp2 ${neura_nghttp2_version} is not the locked ${neura_nghttp2_locked}: "
                "this build is for comparison only")
        else()
            message(FATAL_ERROR "nghttp2 ${neura_nghttp2_version} under ${NEURA_NGHTTP2_ROOT} is not the "
                "locked ${neura_nghttp2_locked}")
        endif()
    endif()
    message(STATUS "Server HTTP/2: nghttp2 ${neura_nghttp2_version} (${NEURA_NGHTTP2_LIBRARY})")

    find_package(Threads REQUIRED)
    # An interface library, not an imported one, so the pinned headers are
    # an ordinary -I directory ahead of any other nghttp2 (see neura_openssl).
    add_library(neura_nghttp2 INTERFACE)
    target_include_directories(neura_nghttp2 INTERFACE "${NEURA_NGHTTP2_INCLUDE_DIR}")
    # Without nghttp2's deprecated ssize_t API: Neura calls only the *2 forms
    # (the Windows build needs this, cmake/windows/server-components.cmake).
    target_compile_definitions(neura_nghttp2 INTERFACE NGHTTP2_NO_SSIZE_T)
    target_link_libraries(neura_nghttp2 INTERFACE "${NEURA_NGHTTP2_LIBRARY}")
    target_link_libraries(neura_nvm PRIVATE neura_nghttp2)
    target_compile_definitions(neura_nvm PRIVATE NEURA_NVM_HTTP2)
    target_sources(neura_server_http PRIVATE src/server/http2_connection.cpp)
    target_link_libraries(neura_server_http PUBLIC neura_nghttp2 Threads::Threads)
    target_compile_definitions(neura_server_http PUBLIC NEURA_SERVER_HTTP2_ENABLED)
endif()

# --- The Neura tools (docs/design/Products030.md) ------------------------------
# `neura` is a dispatcher: each command runs a sibling tool from the same
# directory. The code the tools share is in two shared libraries in
# lib/neura, named with the full version: libneura-core (image format, NVM
# with its tiers and JIT, kernels, host services, runner, and the commands of
# the execution core) and libneura-sdk (compiler, decompiler and editor
# tools), which needs libneura-core. A tool is a small executable that finds
# them through its RPATH, relative to itself, so an installation can move.
# The core tools load libneura-core only. Tests keep linking the static
# libraries below.

# The registry: data, the version line and the usage text. The dispatcher
# links only this.
add_library(neura_cli_registry STATIC src/cli/tool_registry.cpp)
target_include_directories(neura_cli_registry PUBLIC src PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
neura_target_defaults(neura_cli_registry)

# A tool's start: the dispatch token, --help, --version, the real path.
add_library(neura_cli_tool STATIC src/cli/tool.cpp)
# tool.cpp starts the thread that runs a tool's compiler work.
find_package(Threads REQUIRED)
target_link_libraries(neura_cli_tool PUBLIC neura_cli_registry neura_platform Threads::Threads)
neura_target_defaults(neura_cli_tool)

# The protocol of the runtime service (docs/design/Service030.md): pure
# data handling, shared by the client in neura-run and by neurad.
add_library(neura_service_protocol STATIC src/service/protocol.cpp)
target_include_directories(neura_service_protocol PUBLIC src)
neura_target_defaults(neura_service_protocol)

# The option reader and the commands of the execution core: run, inspect,
# inspect-image, doctor, update and uninstall, and the update notice.
add_library(neura_cli_core STATIC
    src/cli/argument_lists.cpp
    src/cli/commands_inspect.cpp
    src/cli/commands_run.cpp
    src/cli/driver_core.cpp
    src/cli/gpu_run.cpp
    src/cli/lifecycle.cpp
    src/cli/options.cpp
    src/cli/serve.cpp
    src/launcher/descriptor.cpp
    src/tooling/inspect.cpp
)
if(NOT WIN32)
    # The runtime service (docs/design/Service030.md): the client of
    # `run --runtime`, the `runtime` commands, and neurad's supervisor and
    # worker, which link the execution core only.
    target_sources(neura_cli_core PRIVATE
        src/service/client.cpp
        src/service/connect.cpp
        src/service/control.cpp
        src/service/launch.cpp
        src/service/login.cpp
        src/service/supervisor.cpp
        src/service/system.cpp
        src/service/worker.cpp
    )
    target_link_libraries(neura_cli_core PUBLIC neura_service_protocol ${CMAKE_DL_LIBS})
    target_compile_definitions(neura_cli_core PUBLIC NEURA_HAS_SERVICE=1)
elseif(NEURA_WINDOWS_SERVICE)
    neura_windows_hook(service_sources)
endif()
target_include_directories(neura_cli_core PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_link_libraries(neura_cli_core PUBLIC neura_cli_tool neura_runner neura_lifecycle)
if(TARGET neura_sql)
    # neura run and neura test take --sql-pool (docs/runtime/Sql.md).
    target_link_libraries(neura_cli_core PUBLIC neura_sql)
endif()
if(NEURA_HAS_GPU)
    # The GPU options change the layout of the option types, so every user of
    # them is built with the same setting.
    target_link_libraries(neura_cli_core PUBLIC neura_gpu)
    target_compile_definitions(neura_cli_core PUBLIC NEURA_HAS_GPU=1)
endif()
neura_target_defaults(neura_cli_core)

if(NEURA_SDK)
# The commands of the SDK: the compiler's, test, the decompiler's, the
# reference pages, the debug adapter, and the driver that renders source
# diagnostics.
add_library(neura_cli_sdk STATIC
    src/cli/build_progress.cpp
    src/cli/contracts.cpp
    src/cli/commands_compile.cpp
    src/cli/fix.cpp
    src/cli/commands_test.cpp
    src/cli/driver_sdk.cpp
)
if(WIN32)
    target_sources(neura_cli_sdk PRIVATE src/cli/windows_c_import.cpp)
endif()
target_link_libraries(neura_cli_sdk PUBLIC neura_cli_core neura_compiler PRIVATE neura_app)
neura_target_defaults(neura_cli_sdk)

add_library(neura_cli_artifact STATIC src/cli/commands_artifact.cpp)
target_link_libraries(neura_cli_artifact PUBLIC neura_cli_sdk neura_decompiler)
neura_target_defaults(neura_cli_artifact)

add_library(neura_cli_explain STATIC src/cli/commands_explain.cpp src/cli/explain.cpp)
target_include_directories(neura_cli_explain PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_link_libraries(neura_cli_explain PUBLIC neura_cli_sdk)
neura_target_defaults(neura_cli_explain)

add_library(neura_cli_tags STATIC src/cli/commands_tags.cpp)
target_link_libraries(neura_cli_tags PUBLIC neura_cli_sdk)
neura_target_defaults(neura_cli_tags)

add_library(neura_cli_debug STATIC src/tooling/debug.cpp)
target_link_libraries(neura_cli_debug PUBLIC neura_cli_sdk)
neura_target_defaults(neura_cli_debug)
endif()

set(NEURA_LIBRARY_DIRECTORY "lib/neura")
# In the build tree the tools are in the build directory and the libraries
# in its lib/neura; installed, the tools are in bin/ and the libraries in
# lib/neura.
if(APPLE)
    set(neura_build_rpath "@loader_path/${NEURA_LIBRARY_DIRECTORY}")
    set(neura_install_rpath "@loader_path/../${NEURA_LIBRARY_DIRECTORY}")
else()
    set(neura_build_rpath "$ORIGIN/${NEURA_LIBRARY_DIRECTORY}")
    set(neura_install_rpath "$ORIGIN/../${NEURA_LIBRARY_DIRECTORY}")
endif()

# neura_add_shared(<target> <name> <component> <first> <static libraries>...):
# the shared library lib<name>-<full version> holding every object of the
# given static libraries. <first> (or "none") is a shared library linked
# ahead of them, so that the new library takes every symbol <first> defines
# from it instead of from the archives.
function(neura_add_shared target name component first)
    if(WIN32)
        # A self-contained DLL in bin/ (W04): no process loads two Neura
        # DLLs, so <first> is not linked.
        neura_windows_add_shared(${target} ${name} ${component} ${ARGN})
        return()
    endif()
    add_library(${target} SHARED src/cli/shared_library.cpp)
    if(first STREQUAL "none")
        set(first)
    endif()
    set(archives)
    foreach(library IN LISTS ARGN)
        if(APPLE)
            list(APPEND archives "-Wl,-force_load,$<TARGET_FILE:${library}>")
        else()
            list(APPEND archives "$<TARGET_FILE:${library}>")
        endif()
    endforeach()
    # <first> follows the objects that need it, so that a linker that drops
    # unneeded libraries (--as-needed) sees their references.
    if(APPLE)
        target_link_libraries(${target} PRIVATE ${archives} ${first})
    else()
        target_link_libraries(${target} PRIVATE -Wl,--whole-archive ${archives} -Wl,--no-whole-archive ${first})
        # Calls between the library's own functions bind inside it; data,
        # such as the static variables of inline functions that both
        # libraries and the tools share, stays unified across them.
        target_link_options(${target} PRIVATE -Wl,-Bsymbolic-functions -Wl,--no-undefined)
    endif()
    # The dependencies of the archives (libffi, the loader, other archives
    # whose symbols another shared library already defines).
    target_link_libraries(${target} PRIVATE ${ARGN})
    add_dependencies(${target} ${ARGN})
    set_target_properties(${target} PROPERTIES
        OUTPUT_NAME "${name}-${NEURA_VERSION_FULL}"
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/${NEURA_LIBRARY_DIRECTORY}"
        INSTALL_NAME_DIR "@rpath")
    # libneura-sdk finds libneura-core beside itself.
    if(APPLE)
        set_target_properties(${target} PROPERTIES BUILD_RPATH "@loader_path" INSTALL_RPATH "@loader_path")
    else()
        set_target_properties(${target} PROPERTIES BUILD_RPATH "$ORIGIN" INSTALL_RPATH "$ORIGIN")
    endif()
    if(NEURA_PORTABLE_RELEASE AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
        # No dependency on the host's C++ runtime: libneura-core holds it.
        target_link_options(${target} PRIVATE -static-libstdc++ -static-libgcc)
    endif()
    neura_target_defaults(${target})
    install(TARGETS ${target} LIBRARY DESTINATION "${NEURA_LIBRARY_DIRECTORY}" COMPONENT ${component})
endfunction()

set(neura_core_archives neura_cli_core neura_cli_tool neura_cli_registry neura_runner neura_nvm neura_lift neura_circuit
    neura_nvr neura_kernels neura_lifecycle neura_service_protocol neura_platform)
if(NEURA_HAS_GPU)
    list(APPEND neura_core_archives neura_gpu)
endif()
if(TARGET neura_sql)
    list(APPEND neura_core_archives neura_sql)
endif()
if(WIN32)
    # neura-run's project layer (defined below): every tool of the core is in
    # the core DLL.
    list(APPEND neura_core_archives neura_app neura_project)
endif()
neura_add_shared(neura_core_library neura-core core none ${neura_core_archives})
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$" AND CMAKE_SIZEOF_VOID_P EQUAL 8)
    # Code and constants at multiples of 2 MiB, for the worker zygote's huge
    # pages. Only speed depends on it, so another linker keeps its layout:
    # gold cannot add to its own script, and lld orders the segments its way.
    separate_arguments(neura_linker_flags UNIX_COMMAND "${CMAKE_CXX_FLAGS} ${CMAKE_SHARED_LINKER_FLAGS}")
    execute_process(COMMAND "${CMAKE_CXX_COMPILER}" ${neura_linker_flags} -Wl,--version
        OUTPUT_VARIABLE neura_linker_version ERROR_QUIET)
    if(neura_linker_version MATCHES "(^|\n)GNU ld ")
        set(NEURA_HUGE_SEGMENTS ON)
        set(neura_segments_script "${CMAKE_CURRENT_SOURCE_DIR}/cmake/huge-segments.ld")
        target_sources(neura_core_library PRIVATE src/platform/segment_gaps.cpp)
        target_link_options(neura_core_library PRIVATE "-Wl,-T,${neura_segments_script}")
        set_property(TARGET neura_core_library APPEND PROPERTY LINK_DEPENDS "${neura_segments_script}")
    endif()
endif()
if(NEURA_ENABLE_SERVER_TLS AND NOT APPLE AND NOT WIN32)
    # The static OpenSSL of the TLS streams stays private to the library, so
    # the server host's own copy (src/server/http_tls.cpp) cannot interpose.
    target_link_options(neura_core_library PRIVATE "-Wl,--exclude-libs,libssl.a:libcrypto.a")
    if(NEURA_ENABLE_POSTGRES)
        # libpq and its support archives stay private too, so a program that
        # loads a system libpq through C import binds to its own copy.
        target_link_options(neura_core_library PRIVATE
            "-Wl,--exclude-libs,libpq.a:libpgcommon_shlib.a:libpgport_shlib.a")
    endif()
endif()
if(NEURA_PORTABLE_RELEASE AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # The C++ runtime lives in libneura-core, whole, and the SDK library and
    # the tools take it from there; each needs only the C library, libm and
    # the loader from the host.
    execute_process(COMMAND "${CMAKE_CXX_COMPILER}" -print-file-name=libstdc++.a
        OUTPUT_VARIABLE NEURA_PORTABLE_LIBSTDCXX OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(NOT IS_ABSOLUTE "${NEURA_PORTABLE_LIBSTDCXX}" OR NOT EXISTS "${NEURA_PORTABLE_LIBSTDCXX}")
        message(FATAL_ERROR "NEURA_PORTABLE_RELEASE needs the static C++ runtime (libstdc++.a)")
    endif()
    target_link_libraries(neura_core_library PRIVATE -Wl,--whole-archive "${NEURA_PORTABLE_LIBSTDCXX}" -Wl,--no-whole-archive)
    # libffi's static archive is often not position independent; its symbols
    # stay private to the library, which lets the linker resolve its
    # PC-relative references.
    target_link_options(neura_core_library PRIVATE "-Wl,--exclude-libs,libffi.a")
endif()
if(NEURA_SDK)
    # The project layer (neura_app, neura_project; defined below) is in the SDK library once, for neurac and
    # the project tools. neura-run, a core tool, keeps its own static copy, so that a runtime-only
    # installation runs bundles without libneura-sdk.
    neura_add_shared(neura_sdk_library neura-sdk sdk neura_core_library neura_cli_sdk neura_cli_artifact neura_cli_explain
        neura_cli_tags neura_cli_debug neura_compiler neura_decompiler neura_libclang neura_app neura_project)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        # Build the held-out benchmark tool with this SDK's headers and libraries.
        add_executable(neura-held-out EXCLUDE_FROM_ALL tests/bench-wall/held-out.cpp)
        target_include_directories(neura-held-out PRIVATE src)
        target_link_libraries(neura-held-out PRIVATE neura_core_library neura_sdk_library)
        set(held_out_headers src/cli/benchmark.hpp src/cli/gpu_run.hpp src/cli/options.hpp src/nvm/compile_observer.hpp
            src/nvm/host.hpp src/nvm/machine.hpp src/nvm/tier1.hpp src/nvm/tier3.hpp src/nvr/format.hpp
            src/runner/runner.hpp)
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${held_out_headers})
        set(held_out_header_hashes "")
        foreach(header IN LISTS held_out_headers)
            file(SHA256 "${CMAKE_CURRENT_SOURCE_DIR}/${header}" header_hash)
            string(APPEND held_out_header_hashes "${header}=${header_hash}\n")
        endforeach()
        string(SHA256 held_out_header_fingerprint "${held_out_header_hashes}")
        target_compile_definitions(neura-held-out PRIVATE
            NEURA_BENCH_HEADER_SHA256="${held_out_header_fingerprint}"
            NEURA_BENCH_COMPILER="${CMAKE_CXX_COMPILER_ID}-${CMAKE_CXX_COMPILER_VERSION}")
        if(NEURA_HAS_GPU)
            target_compile_definitions(neura-held-out PRIVATE NEURA_HAS_GPU=1)
        endif()
        if(TARGET neura_sql)
            target_compile_definitions(neura-held-out PRIVATE NEURA_HAS_SQL)
        endif()
        set_target_properties(neura-held-out PROPERTIES BUILD_RPATH "${neura_build_rpath}"
            INSTALL_RPATH "${neura_install_rpath}")
        install(TARGETS neura-held-out RUNTIME DESTINATION bin COMPONENT benchmark EXCLUDE_FROM_ALL)
        if(NEURA_PORTABLE_RELEASE)
            target_link_options(neura-held-out PRIVATE -static-libstdc++ -static-libgcc)
        endif()
        neura_target_defaults(neura-held-out)
    endif()
endif()

set(NEURA_TOOL_TARGETS)
# neura_add_tool(<name> <component> <source> <shared libraries>...): one
# executable in bin/, named <name> in the build tree and the install.
function(neura_add_tool name component source)
    if(WIN32)
        # The tool's code goes into its product DLL and ${name}.exe is a stub.
        neura_windows_add_tool(${name} ${source} ${ARGN})
        if(NOT component STREQUAL "service")
            install(TARGETS ${name} RUNTIME DESTINATION bin COMPONENT ${component})
        endif()
        set(NEURA_TOOL_TARGETS ${NEURA_TOOL_TARGETS} ${name} PARENT_SCOPE)
        return()
    endif()
    add_executable(${name} ${source})
    target_link_libraries(${name} PRIVATE ${ARGN})
    target_include_directories(${name} PRIVATE src "${CMAKE_CURRENT_BINARY_DIR}/generated")
    if(NEURA_HAS_GPU)
        target_compile_definitions(${name} PRIVATE NEURA_HAS_GPU=1)
    endif()
    set_target_properties(${name} PROPERTIES BUILD_RPATH "${neura_build_rpath}" INSTALL_RPATH "${neura_install_rpath}")
    if(name STREQUAL "neura-run" OR name STREQUAL "neura-server-host")
        # Packages use bin/ and lib/neura/ even when made directly from a
        # build tree. Both tools must also find the library in that layout.
        set_property(TARGET ${name} APPEND PROPERTY BUILD_RPATH "${neura_install_rpath}")
        set_property(TARGET ${name} PROPERTY BUILD_RPATH_USE_ORIGIN TRUE)
    endif()
    if(NEURA_PORTABLE_RELEASE AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
        target_link_options(${name} PRIVATE -static-libstdc++ -static-libgcc)
    endif()
    neura_target_defaults(${name})
    if(NOT component STREQUAL "service")
        install(TARGETS ${name} RUNTIME DESTINATION bin COMPONENT ${component})
    endif()
    set(NEURA_TOOL_TARGETS ${NEURA_TOOL_TARGETS} ${name} PARENT_SCOPE)
endfunction()

# What a tool's own code needs beyond neura_add_tool: on Windows that code is
# in its product DLL, elsewhere in the tool's executable.
# neura_tool_link_libraries(<tool> <items>...) links the items privately.
function(neura_tool_link_libraries tool)
    if(WIN32)
        get_target_property(tool ${tool} NEURA_TOOL_LIBRARY)
    endif()
    target_link_libraries(${tool} PRIVATE ${ARGN})
endfunction()
# neura_tool_add_dependencies(<tool> <targets>...): builds the targets before
# the tool's code is linked.
function(neura_tool_add_dependencies tool)
    if(WIN32)
        get_target_property(tool ${tool} NEURA_TOOL_LIBRARY)
    endif()
    add_dependencies(${tool} ${ARGN})
endfunction()
# neura_tool_compile_definitions(<tool> <definitions>...): private definitions
# of the tool's source only.
function(neura_tool_compile_definitions tool)
    if(WIN32)
        get_target_property(entry ${tool} NEURA_TOOL_ENTRY_SOURCE)
        set_property(SOURCE "${entry}" APPEND PROPERTY COMPILE_DEFINITIONS ${ARGN})
    else()
        target_compile_definitions(${tool} PRIVATE ${ARGN})
    endif()
endfunction()

neura_add_tool(neura-run core src/cli/tools/neura-run.cpp neura_core_library)
neura_add_tool(neura-inspect core src/cli/tools/neura-inspect.cpp neura_core_library)
neura_add_tool(neura-doctor core src/cli/tools/neura-doctor.cpp neura_core_library)
neura_add_tool(neura-update core src/cli/tools/neura-update.cpp neura_core_library)
neura_add_tool(neura-uninstall core src/cli/tools/neura-uninstall.cpp neura_core_library)
if(NOT WIN32 OR NEURA_WINDOWS_SERVICE)
    # The service component. `cmake --install` of every component leaves it
    # out, so the SDK's prefix is unchanged; `--component service` adds it.
    neura_add_tool(neurad service src/cli/tools/neurad.cpp neura_core_library)
    install(TARGETS neurad RUNTIME DESTINATION bin COMPONENT service EXCLUDE_FROM_ALL)
endif()
if(NEURA_SDK)
    foreach(tool IN ITEMS neurac neura-test neura-doc neura-cbind neura-decompile neura-asm neura-disasm neura-explain
            neura-tags neura-debug neura-lsp neura-fmt)
        neura_add_tool(${tool} sdk src/cli/tools/${tool}.cpp neura_core_library neura_sdk_library)
    endforeach()
    # The doctor reports libclang through the C import stage's probe, which
    # loads libclang only when it runs. It takes that one object from the
    # static compiler library, so it does not load libneura-sdk.
    neura_tool_link_libraries(neura-doctor "$<TARGET_FILE:neura_compiler>"
        "$<TARGET_FILE:neura_libclang>" ${CMAKE_DL_LIBS})
    neura_tool_add_dependencies(neura-doctor neura_compiler neura_libclang)
    neura_tool_compile_definitions(neura-doctor NEURA_DOCTOR_PROBES_LIBCLANG=1)
endif()

# The dispatcher links the registry only.
add_executable(neura src/cli/main.cpp)
target_link_libraries(neura PRIVATE neura_cli_registry neura_platform)
if(WIN32)
    target_link_libraries(neura PRIVATE neura_cli_tool)
endif()
# Every command starts neura and then its tool, so neura starts as fast as
# it can: on Linux it is a static executable, which the loader does not
# relocate, where the C library has a static form. A sanitizer build turns
# this off, since a static executable cannot carry the sanitizer runtime.
option(NEURA_STATIC_DISPATCHER "Link the neura dispatcher statically on Linux" ON)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NEURA_STATIC_DISPATCHER)
    find_library(NEURA_DISPATCHER_STATIC_LIBC NAMES libc.a)
    if(NEURA_DISPATCHER_STATIC_LIBC)
        target_link_options(neura PRIVATE -static)
    else()
        target_link_options(neura PRIVATE -static-libstdc++ -static-libgcc)
    endif()
endif()
target_include_directories(neura PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
# Building neura builds every tool it starts and the launchers, so a test or
# a workflow that builds the target neura gets a complete set.
add_dependencies(neura ${NEURA_TOOL_TARGETS})
if(TARGET neura_launcher)
    add_dependencies(neura neura_launcher)
endif()
if(TARGET neura_launcher_static)
    add_dependencies(neura neura_launcher_static)
endif()
neura_target_defaults(neura)

install(TARGETS neura RUNTIME DESTINATION bin COMPONENT core)
install(FILES LICENSE DESTINATION share/doc/neura COMPONENT core)
# The licence texts of the server components this build links statically,
# which packaging/build-server-components.sh copies out of the verified
# sources: they ship with the core component, beside Neura's own. A release
# build (NEURA_PORTABLE_RELEASE) that links one of them refuses to configure
# without its text.
set(NEURA_COMPONENT_LICENSES "" CACHE PATH
    "The licenses directory that packaging/build-server-components.sh writes")
set(neura_component_license_files)
if(NEURA_ENABLE_SERVER_TLS)
    list(APPEND neura_component_license_files openssl-LICENSE.txt)
endif()
if(NEURA_ENABLE_SERVER_HTTP2)
    list(APPEND neura_component_license_files nghttp2-COPYING)
endif()
if(NEURA_ENABLE_POSTGRES)
    list(APPEND neura_component_license_files postgresql-COPYRIGHT)
endif()
if(neura_component_license_files)
    if(NEURA_COMPONENT_LICENSES)
        set(neura_component_license_paths)
        foreach(file IN LISTS neura_component_license_files)
            if(NOT EXISTS "${NEURA_COMPONENT_LICENSES}/${file}")
                message(FATAL_ERROR "${NEURA_COMPONENT_LICENSES}/${file} is missing")
            endif()
            list(APPEND neura_component_license_paths "${NEURA_COMPONENT_LICENSES}/${file}")
        endforeach()
        install(FILES ${neura_component_license_paths} DESTINATION share/doc/neura/third-party COMPONENT core)
    elseif(NEURA_PORTABLE_RELEASE)
        message(FATAL_ERROR "A release build that links ${neura_component_license_files} needs their texts: "
            "pass -DNEURA_COMPONENT_LICENSES=<prefix>/licenses from packaging/build-server-components.sh")
    endif()
endif()
# The WHATWG HTML entity table that the template lexer embeds (third_party/whatwg-html).
install(FILES third_party/whatwg-html/LICENSE DESTINATION share/doc/neura
    RENAME LICENSE-WHATWG-HTML COMPONENT sdk)
# The third install component, service, holds neurad when its target exists
# (docs/design/Service030.md). Without it the component is empty, and
# packaging/make-archive.sh still writes its manifest with no tool or file
# (docs/design/Lifecycle030.md).
if(NEURA_SDK)
    install(DIRECTORY stdlib/ DESTINATION share/neura/stdlib OPTIONAL COMPONENT sdk
        FILES_MATCHING PATTERN "*.nra")
    # What `neura build --target` puts in a web bundle and `neura run` starts a desktop bundle with
    # (docs/design/Projects030.md): the page modules of the browser runtime, its nvm.wasm and nvm.mjs when
    # this build has them, and the desktop host's main.js and preload.js.
    set(NEURA_WEB_RUNTIME_DIR "${CMAKE_CURRENT_SOURCE_DIR}/build/wasm-runtime" CACHE PATH
        "Directory holding nvm.wasm and nvm.mjs for the browser checks")
    install(FILES hosts/web/boot.mjs hosts/web/early.js hosts/web/dom.mjs hosts/web/fetch.mjs hosts/web/nvm.js hosts/web/ui.mjs
        hosts/web/ui-wire.mjs DESTINATION share/neura/web COMPONENT sdk)
    if(EXISTS "${NEURA_WEB_RUNTIME_DIR}/nvm.wasm" AND EXISTS "${NEURA_WEB_RUNTIME_DIR}/nvm.mjs")
        install(FILES "${NEURA_WEB_RUNTIME_DIR}/nvm.wasm" "${NEURA_WEB_RUNTIME_DIR}/nvm.mjs"
            DESTINATION share/neura/web COMPONENT sdk)
    endif()
endif()

include(CTest)

option(NEURA_TEST_HEAP_TRACE "Trace the whole heap before the sweep of every collection, for tests" OFF)
if(BUILD_TESTING AND NEURA_SDK AND NEURA_TEST_HEAP_TRACE)
    set_property(SOURCE src/nvm/machine.cpp APPEND PROPERTY COMPILE_DEFINITIONS NEURA_TEST_HEAP_TRACE=1)
endif()

option(NEURA_TEST_FRAME_HOOKS "Build Tier 3 frame replay and liveness audit hooks for tests" OFF)
if(BUILD_TESTING AND NEURA_SDK AND NEURA_TEST_FRAME_HOOKS)
    set_property(SOURCE
        src/nvm/machine.cpp src/nvm/tier3_build.cpp src/nvm/tier3_range.cpp src/jit/tier3_emit.cpp
        tests/backend/tier3_native_tests.cpp tests/backend/tier3_host_tests.cpp tests/backend/tier3_task_tests.cpp
        APPEND PROPERTY COMPILE_DEFINITIONS NEURA_TEST_FRAME_HOOKS=1)
endif()

if(BUILD_TESTING AND NEURA_ENABLE_SERVER_TLS)
    find_program(NEURA_SERVER_TEST_OPENSSL NAMES openssl)
    if(NOT NEURA_SERVER_TEST_OPENSSL OR NOT EXISTS "${NEURA_SERVER_TEST_OPENSSL}")
        message(FATAL_ERROR "TLS tests generate loopback certificates with the openssl CLI. Set NEURA_SERVER_TEST_OPENSSL to its path or configure with BUILD_TESTING=OFF.")
    endif()
endif()

if(NEURA_SDK)
# The libclang C API headers and a loader that opens the system libclang at
# run time, for C header imports. Building Neura never links libclang.
set(NEURA_LIBCLANG_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/neura-libclang")
if(NOT EXISTS "${NEURA_LIBCLANG_DIR}/include/clang-c/Index.h")
    message(FATAL_ERROR
        "The neura-libclang submodule is missing: "
        "${NEURA_LIBCLANG_DIR}/include/clang-c/Index.h does not exist.\n"
        "Fetch it from the repository root with:\n"
        "  git submodule sync --recursive\n"
        "  git submodule update --init --recursive\n"
        "Add --depth 1 to the update for a shallow checkout.")
endif()
set(NEURA_LIBCLANG_TESTS ${BUILD_TESTING})
add_subdirectory(third_party/neura-libclang)
endif()

if(BUILD_TESTING)
    # Published vectors and boundary cases for each kernel family, plus the
    # math vectors of tests/stdlib/math/support/math-vectors.nra.
    add_executable(neura_kernel_tests tests/kernels/kernel_tests.cpp tests/kernels/encoding_portable.c)
    target_link_libraries(neura_kernel_tests PRIVATE neura_kernels)
    neura_target_defaults(neura_kernel_tests)
    foreach(suite IN ITEMS abi digest encoding text integer hash sort math table)
        add_test(NAME kernels-${suite}
            COMMAND neura_kernel_tests ${suite} "${CMAKE_CURRENT_SOURCE_DIR}")
    endforeach()

    # Every kernel of the table called with random and boundary arguments in
    # exactly sized allocations, each call twice with other buffer contents
    # (docs/design/MemorySafety031.md, gap 20). Under the address and
    # undefined-behavior sanitizers it reports any access past a length, a
    # capacity or a state; the long campaigns run by hand, in the fuzz slot.
    add_executable(neura_kernel_fuzz tests/fuzz/kernel_fuzz.cpp)
    target_link_libraries(neura_kernel_fuzz PRIVATE neura_kernels)
    neura_target_defaults(neura_kernel_fuzz)
    add_test(NAME kernel-fuzz COMMAND neura_kernel_fuzz run --seed 1 --iterations 200)
    add_test(NAME kernel-fuzz-exponents COMMAND neura_kernel_fuzz exponents)

    # The platform layer, one entry per module, on every host.
    add_executable(neura_platform_tests tests/platform/platform_tests.cpp)
    target_link_libraries(neura_platform_tests PRIVATE neura_platform)
    neura_target_defaults(neura_platform_tests)
    foreach(suite IN ITEMS text process file console socket dynlib environment dirs pages)
        add_test(NAME platform-${suite} COMMAND neura_platform_tests ${suite})
        set_tests_properties(platform-${suite} PROPERTIES TIMEOUT 120)
    endforeach()

    # The portable helpers in src/util. Int128 is a struct only with MSVC and
    # clang-cl; elsewhere the same expected values check __int128.
    add_executable(neura_util_tests tests/platform/util_tests.cpp)
    target_include_directories(neura_util_tests PRIVATE src)
    target_link_libraries(neura_util_tests PRIVATE Threads::Threads)
    neura_target_defaults(neura_util_tests)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        # The test sees how threads are created, and refuses one.
        target_compile_definitions(neura_util_tests PRIVATE NEURA_TEST_WRAP_THREADS)
        target_link_options(neura_util_tests PRIVATE -Wl,--wrap=pthread_create)
    endif()
    foreach(suite IN ITEMS int128 line-endings detached-thread)
        add_test(NAME util-${suite} COMMAND neura_util_tests ${suite})
    endforeach()
    # Threads that nobody joins are started with util/detached_thread.hpp.
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    add_test(NAME util-detached-thread-use COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/platform/detached-thread-use.py" "${CMAKE_CURRENT_SOURCE_DIR}/src")

    # Synthetic PE files exercise the container reader on every native host.
    add_executable(neura_pe_container_tests tests/native/pe_container_cases.cpp)
    target_link_libraries(neura_pe_container_tests PRIVATE neura_runner)
    neura_target_defaults(neura_pe_container_tests)
    add_test(NAME native-pe-container COMMAND neura_pe_container_tests
        "$<TARGET_FILE_DIR:neura_pe_container_tests>/native-pe-container-test.exe")
endif()

add_library(neura_project STATIC EXCLUDE_FROM_ALL
    src/project/toml.cpp
    src/project/manifest.cpp
    src/project/lock.cpp
    src/project/resolve.cpp
    src/project/bundle.cpp
)
target_include_directories(neura_project PUBLIC src)
target_link_libraries(neura_project PRIVATE neura_hash)
neura_target_defaults(neura_project)

# The project tools' shared layer (docs/design/Projects030.md): `neura build
# --project`, `neura run <bundle>`, and the neura-new, neura-dev and
# neura-package tools.
add_library(neura_app STATIC EXCLUDE_FROM_ALL src/app/project.cpp src/app/run_bundle.cpp src/app/build_command.cpp
    src/app/closure.cpp)
target_include_directories(neura_app PUBLIC src PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_link_libraries(neura_app PUBLIC neura_project PRIVATE neura_hash neura_migration_files)
if(NEURA_ENABLE_POSTGRES)
    target_compile_definitions(neura_app PRIVATE NEURA_HAS_POSTGRES_PROVIDER)
endif()
if(NEURA_ENABLE_SERVER_TLS)
    target_compile_definitions(neura_app PRIVATE NEURA_HAS_TLS_PROVIDER)
endif()
neura_target_defaults(neura_app)
# neura-run belongs to the core (docs/design/Products030.md) and links the layer statically; neurac and the
# project tools take it from libneura-sdk.
neura_tool_link_libraries(neura-run neura_app)
if(NEURA_SDK)
    # `neura new` (src/app/new.cpp) and the project templates it copies.
    neura_add_tool(neura-new sdk src/app/new.cpp neura_core_library neura_sdk_library)
    add_dependencies(neura neura-new)
    install(DIRECTORY templates/ DESTINATION share/neura/templates COMPONENT sdk)
    # `neura package` (src/app/package.cpp); a desktop package goes through the desktop packager, which finds
    # the desktop host in hosts/desktop beside its own parent directory, as in this repository.
    neura_add_tool(neura-package sdk src/app/package.cpp neura_core_library neura_sdk_library)
    add_dependencies(neura neura-package)
    # A standalone package carries its own runner, host and runtime. Its
    # extractor links only the platform and hash libraries, both static.
    add_executable(neura_app_launcher src/app/standalone.cpp)
    target_link_libraries(neura_app_launcher PRIVATE neura_platform neura_hash)
    set_target_properties(neura_app_launcher PROPERTIES OUTPUT_NAME "neura-app-launcher"
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/lib/neura")
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        target_link_options(neura_app_launcher PRIVATE -static-libstdc++ -static-libgcc)
    elseif(MINGW)
        target_link_options(neura_app_launcher PRIVATE -municode)
    endif()
    neura_target_defaults(neura_app_launcher)
    install(TARGETS neura_app_launcher RUNTIME DESTINATION lib/neura COMPONENT sdk)
    add_dependencies(neura-package neura_app_launcher)
    # `neura dev` (src/app/dev.cpp): build, run and rebuild in the foreground.
    # On Windows it needs the job-based host control of cmake/windows/project-tools.cmake.
    if(NOT WIN32 OR NEURA_WINDOWS_DEV)
        neura_add_tool(neura-dev sdk src/app/dev.cpp neura_core_library neura_sdk_library)
        add_dependencies(neura neura-dev)
    endif()
    install(FILES scripts/package-desktop.py DESTINATION share/neura/scripts COMPONENT sdk)
    install(FILES hosts/desktop/main.js hosts/desktop/preload.js DESTINATION share/neura/hosts/desktop COMPONENT sdk)
    install(FILES LICENSE DESTINATION share/neura COMPONENT sdk)
endif()

# The server host (docs/design/Backend030.md): listeners, TLS when
# NEURA_ENABLE_SERVER_TLS is on, and one request-worker process per request.
# The same executable is the worker, in its --worker mode. It is a tool of
# the core component: its worker objects call the runner, the NVM and the SQL
# providers in libneura-core, which it loads like the other core tools.
if(UNIX AND NOT EMSCRIPTEN)
    find_package(Threads REQUIRED)
    add_library(neura_server_worker STATIC src/server/worker_messages.cpp src/server/request_worker.cpp
        src/server/worker_zygote.cpp src/server/huge_segments.cpp src/server/sql_channel.cpp src/server/sql_host.cpp src/server/worker_calls.cpp)
    target_include_directories(neura_server_worker PUBLIC src PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
    target_link_libraries(neura_server_worker PUBLIC neura_server_worker_wire)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        target_sources(neura_server_worker PRIVATE src/server/prepared_mux_worker.cpp src/server/prepared_mux_supervisor.cpp
            src/server/prepared_scoped_supervisor.cpp src/server/prepared_scoped_worker.cpp
            src/server/prepared_stream_supervisor.cpp src/server/prepared_stream_worker.cpp
            src/server/prepared_scoped_stream.cpp src/server/prepared_scoped_stream_worker.cpp
            src/server/prepared_credited_ingress.cpp src/nvm/reactor_wakeup.cpp)
    endif()
    if(TARGET neura_sql)
        target_compile_definitions(neura_server_worker PUBLIC NEURA_HAS_SQL)
    endif()
    neura_target_defaults(neura_server_worker)
    neura_add_tool(neura-server-host core src/server/server_host.cpp neura_server_worker neura_server_listeners
        neura_server_http neura_core_library Threads::Threads)
    add_dependencies(neura neura-server-host)
    if(NOT WIN32)
        # The host's malloc family, for its zygote's one-shot workers.
        target_sources(neura-server-host PRIVATE src/server/worker_arena.cpp)
        target_link_libraries(neura-server-host PRIVATE ${CMAKE_DL_LIBS})
    endif()
    if(NEURA_CONFINED_SANITIZER)
        neura_confined_sanitizer(neura-server-host)
    endif()
    # Build-tree application entry for the explicitly trusted private V3
    # profile. Intentionally not added through neura_add_tool or installed.
    if(BUILD_TESTING AND NEURA_SDK AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_executable(neura-private-staged-service src/server/private_staged_service.cpp)
        target_link_libraries(neura-private-staged-service PRIVATE neura_server_worker neura_server_listeners
            neura_server_http neura_nvm neura_project neura_hash Threads::Threads)
        neura_target_defaults(neura-private-staged-service)
        add_executable(neura-private-credited-isolated src/server/private_credited_isolated.cpp
            src/server/prepared_credited_http_host.cpp)
        target_link_libraries(neura-private-credited-isolated PRIVATE neura_server_worker neura_server_listeners
            neura_server_http neura_nvm neura_project neura_hash Threads::Threads)
        neura_target_defaults(neura-private-credited-isolated)
        if(NEURA_CONFINED_SANITIZER)
            neura_confined_sanitizer(neura-private-staged-service)
            neura_confined_sanitizer(neura-private-credited-isolated)
        endif()
    endif()
elseif(WIN32)
    neura_windows_hook(server_tools)
endif()
if(TARGET neura_server_worker)
    target_sources(neura_server_worker PRIVATE src/server/web_bundle.cpp src/server/page_render.cpp)
    target_link_libraries(neura_server_worker PRIVATE neura_project)
    if(TARGET neura_sql)
        # Share the host's bounded SQLite allocator and private copy of the amalgamation.
        target_sources(neura_sql PRIVATE src/server/sessions.cpp)
    else()
        target_sources(neura_server_worker PRIVATE src/server/sessions.cpp)
    endif()
endif()

if(BUILD_TESTING AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(neura_native_app_response_gate_tests tests/server/native_app_response_gate_tests.cpp)
    target_include_directories(neura_native_app_response_gate_tests PRIVATE src)
    target_link_libraries(neura_native_app_response_gate_tests PRIVATE neura_nvm Threads::Threads)
    neura_target_defaults(neura_native_app_response_gate_tests)
    if(NEURA_SDK)
        add_test(NAME server-native-app-response-fixture COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DHARNESS=$<TARGET_FILE:neura_native_app_response_gate_tests>"
            "-DPROGRAM=${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures/mux-bodyless-app.nra"
            "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/native-app-response-fixture.nvr"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/native-app-response-fixture.cmake")
        set_tests_properties(server-native-app-response-fixture PROPERTIES TIMEOUT 90 FIXTURES_REQUIRED stdlib)
    endif()
endif()

if(BUILD_TESTING AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(neura_reactor_wakeup_tests
        src/nvm/reactor_wakeup.cpp tests/backend/reactor_wakeup_tests.cpp)
    target_include_directories(neura_reactor_wakeup_tests PRIVATE src)
    target_link_libraries(neura_reactor_wakeup_tests PRIVATE Threads::Threads)
    neura_target_defaults(neura_reactor_wakeup_tests)
    add_test(NAME nvm-reactor-wakeup COMMAND neura_reactor_wakeup_tests)
    set_tests_properties(nvm-reactor-wakeup PROPERTIES TIMEOUT 15)

    add_executable(neura_host_completion_bridge_tests
        src/nvm/reactor_wakeup.cpp src/nvm/host_completion_bridge.cpp
        src/nvm/environment.cpp src/nvm/pending_requests.cpp tests/backend/host_completion_bridge_tests.cpp)
    target_include_directories(neura_host_completion_bridge_tests PRIVATE src)
    target_link_libraries(neura_host_completion_bridge_tests PRIVATE Threads::Threads)
    neura_target_defaults(neura_host_completion_bridge_tests)
    add_test(NAME nvm-host-completion-bridge COMMAND neura_host_completion_bridge_tests)
    set_tests_properties(nvm-host-completion-bridge PROPERTIES TIMEOUT 15)

    add_executable(neura_stepped_host_reactor_tests
        src/nvm/reactor_wakeup.cpp src/nvm/stepped_host_reactor.cpp
        tests/backend/stepped_host_reactor_tests.cpp)
    target_include_directories(neura_stepped_host_reactor_tests PRIVATE src)
    target_link_libraries(neura_stepped_host_reactor_tests PRIVATE neura_nvm Threads::Threads)
    neura_target_defaults(neura_stepped_host_reactor_tests)
    if(NEURA_SDK)
        add_test(NAME nvm-stepped-host-reactor COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DHARNESS=$<TARGET_FILE:neura_stepped_host_reactor_tests>"
            "-DPROGRAM=${CMAKE_CURRENT_SOURCE_DIR}/tests/backend/stepped-host.nra"
            "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/stepped-host.nvr"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/backend/stepped-host.cmake")
        set_tests_properties(nvm-stepped-host-reactor PROPERTIES TIMEOUT 90 FIXTURES_REQUIRED stdlib)
    endif()
endif()

if(BUILD_TESTING AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(neura_dns_blocking_tests tests/backend/dns_blocking_tests.cpp)
    target_link_libraries(neura_dns_blocking_tests PRIVATE neura_nvm Threads::Threads)
    target_include_directories(neura_dns_blocking_tests PRIVATE src)
    target_link_options(neura_dns_blocking_tests PRIVATE -Wl,--wrap=getaddrinfo -Wl,--wrap=connect
        -Wl,--wrap=poll -Wl,--wrap=__poll_chk)
    neura_target_defaults(neura_dns_blocking_tests)
    add_test(NAME nvm-dns-blocking COMMAND neura_dns_blocking_tests)

    add_executable(neura_dns_blocking_unsupported_tests tests/backend/dns_blocking_tests.cpp
        src/nvm/dns_blocking.cpp src/nvm/blocking_pool.cpp)
    target_include_directories(neura_dns_blocking_unsupported_tests PRIVATE src)
    target_link_libraries(neura_dns_blocking_unsupported_tests PRIVATE Threads::Threads)
    target_compile_definitions(neura_dns_blocking_unsupported_tests PRIVATE NEURA_NUMERIC_ADDRESSES_ONLY)
    neura_target_defaults(neura_dns_blocking_unsupported_tests)
    add_test(NAME nvm-dns-blocking-unsupported COMMAND neura_dns_blocking_unsupported_tests)
    set_tests_properties(nvm-dns-blocking nvm-dns-blocking-unsupported PROPERTIES TIMEOUT 15)
endif()

if(BUILD_TESTING AND NOT EMSCRIPTEN)
    add_executable(neura_resource_budget_tests tests/backend/resource_budget_tests.cpp)
    target_include_directories(neura_resource_budget_tests PRIVATE src)
    target_link_libraries(neura_resource_budget_tests PRIVATE Threads::Threads)
    neura_target_defaults(neura_resource_budget_tests)
    add_test(NAME nvm-resource-budget COMMAND neura_resource_budget_tests)
    set_tests_properties(nvm-resource-budget PROPERTIES TIMEOUT 10)

    add_executable(neura_scoped_request_escrow_tests tests/backend/scoped_request_escrow_tests.cpp)
    target_include_directories(neura_scoped_request_escrow_tests PRIVATE src)
    neura_target_defaults(neura_scoped_request_escrow_tests)
    add_test(NAME nvm-scoped-request-escrow COMMAND neura_scoped_request_escrow_tests)
    set_tests_properties(nvm-scoped-request-escrow PROPERTIES TIMEOUT 10)

    add_executable(neura_parallel_trace_tests src/nvm/parallel_trace.cpp tests/backend/parallel_trace_tests.cpp)
    target_include_directories(neura_parallel_trace_tests PRIVATE src)
    target_link_libraries(neura_parallel_trace_tests PRIVATE Threads::Threads)
    neura_target_defaults(neura_parallel_trace_tests)
    add_test(NAME nvm-internal-parallel-trace COMMAND neura_parallel_trace_tests)
    set_tests_properties(nvm-internal-parallel-trace PROPERTIES TIMEOUT 30)

    add_executable(neura_parallel_scheduler_tests tests/backend/parallel_scheduler_tests.cpp)
    target_include_directories(neura_parallel_scheduler_tests PRIVATE src)
    target_link_libraries(neura_parallel_scheduler_tests PRIVATE neura_nvm neura_runner neura_hash Threads::Threads)
    neura_target_defaults(neura_parallel_scheduler_tests)
    add_test(NAME nvm-parallel-scheduler COMMAND neura_parallel_scheduler_tests)
    set_tests_properties(nvm-parallel-scheduler PROPERTIES TIMEOUT 30)

    add_executable(neura_parallel_workers_tests src/nvm/parallel_workers.cpp tests/concurrency/parallel-workers.cpp)
    target_include_directories(neura_parallel_workers_tests PRIVATE src)
    target_link_libraries(neura_parallel_workers_tests PRIVATE Threads::Threads)
    neura_target_defaults(neura_parallel_workers_tests)
    add_test(NAME nvm-parallel-workers COMMAND neura_parallel_workers_tests)
    set_tests_properties(nvm-parallel-workers PROPERTIES TIMEOUT 15)

    add_executable(neura_resident_issue_admission_test
        src/nvm/parallel_workers.cpp src/nvm/parallel_trace.cpp
        tests/concurrency/resident-scope/issue-admission.cpp)
    target_include_directories(neura_resident_issue_admission_test PRIVATE src)
    target_link_libraries(neura_resident_issue_admission_test PRIVATE Threads::Threads)
    neura_target_defaults(neura_resident_issue_admission_test)
    add_test(NAME nvm-resident-issue-admission COMMAND neura_resident_issue_admission_test)
    set_tests_properties(nvm-resident-issue-admission PROPERTIES TIMEOUT 15)

    add_executable(neura_resident_receipt_table_test
        src/nvm/parallel_workers.cpp src/nvm/parallel_trace.cpp
        tests/concurrency/resident-scope/receipt-table.cpp)
    target_include_directories(neura_resident_receipt_table_test PRIVATE src)
    target_link_libraries(neura_resident_receipt_table_test PRIVATE Threads::Threads)
    neura_target_defaults(neura_resident_receipt_table_test)
    add_test(NAME nvm-resident-receipt-table COMMAND neura_resident_receipt_table_test)
    set_tests_properties(nvm-resident-receipt-table PROPERTIES TIMEOUT 15)

    add_executable(neura_mutator_rendezvous_tests
        src/nvm/mutator_rendezvous.cpp tests/concurrency/mutator-rendezvous.cpp)
    target_include_directories(neura_mutator_rendezvous_tests PRIVATE src)
    target_link_libraries(neura_mutator_rendezvous_tests PRIVATE Threads::Threads)
    neura_target_defaults(neura_mutator_rendezvous_tests)
    add_test(NAME nvm-mutator-rendezvous COMMAND neura_mutator_rendezvous_tests)

    add_executable(neura_resident_heap_access_tests tests/concurrency/resident-heap-access.cpp)
    target_include_directories(neura_resident_heap_access_tests PRIVATE src)
    target_link_libraries(neura_resident_heap_access_tests PRIVATE Threads::Threads)
    neura_target_defaults(neura_resident_heap_access_tests)
    add_test(NAME nvm-resident-heap-access COMMAND neura_resident_heap_access_tests)
    set_tests_properties(nvm-resident-heap-access PROPERTIES TIMEOUT 15)

    add_executable(neura_rendezvous_root_tests src/nvm/mutator_rendezvous.cpp
        src/nvm/rendezvous_roots.cpp tests/concurrency/rendezvous-roots.cpp)
    target_include_directories(neura_rendezvous_root_tests PRIVATE src)
    target_link_libraries(neura_rendezvous_root_tests PRIVATE Threads::Threads)
    neura_target_defaults(neura_rendezvous_root_tests)
    add_test(NAME nvm-rendezvous-roots COMMAND neura_rendezvous_root_tests)

    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_executable(neura_private_heap_read_gate_tests src/nvm/mutator_rendezvous.cpp
            src/nvm/rendezvous_roots.cpp src/nvm/parallel_workers.cpp tests/concurrency/private-heap-read-gate.cpp)
        target_include_directories(neura_private_heap_read_gate_tests PRIVATE src)
        target_link_libraries(neura_private_heap_read_gate_tests PRIVATE Threads::Threads)
        neura_target_defaults(neura_private_heap_read_gate_tests)
        add_test(NAME nvm-private-heap-read-gate COMMAND neura_private_heap_read_gate_tests)
        set_tests_properties(nvm-private-heap-read-gate PROPERTIES TIMEOUT 30)

        add_executable(neura_shared_heap_proof_tests src/nvm/mutator_rendezvous.cpp
            src/nvm/rendezvous_roots.cpp src/nvm/shared_heap_proof.cpp tests/concurrency/shared-heap-proof.cpp)
        target_include_directories(neura_shared_heap_proof_tests PRIVATE src)
        target_link_libraries(neura_shared_heap_proof_tests PRIVATE Threads::Threads)
        neura_target_defaults(neura_shared_heap_proof_tests)
        add_test(NAME nvm-internal-shared-heap-proof COMMAND neura_shared_heap_proof_tests)
        set_tests_properties(nvm-internal-shared-heap-proof PROPERTIES TIMEOUT 30)
    endif()

    add_executable(neura_parallel_channel_tests tests/model/parallel_channel.cpp)
    target_include_directories(neura_parallel_channel_tests PRIVATE src)
    target_link_libraries(neura_parallel_channel_tests PRIVATE Threads::Threads)
    neura_target_defaults(neura_parallel_channel_tests)
    add_test(NAME nvm-parallel-channel COMMAND neura_parallel_channel_tests)
    set_tests_properties(nvm-mutator-rendezvous nvm-rendezvous-roots nvm-parallel-channel PROPERTIES TIMEOUT 30)

    add_executable(neura_parallel_select_tests tests/model/parallel_select.cpp)
    target_include_directories(neura_parallel_select_tests PRIVATE src)
    target_link_libraries(neura_parallel_select_tests PRIVATE Threads::Threads)
    neura_target_defaults(neura_parallel_select_tests)
    add_test(NAME nvm-parallel-select COMMAND neura_parallel_select_tests)
    set_tests_properties(nvm-parallel-select PROPERTIES TIMEOUT 30)

    if(NEURA_SDK AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_executable(neura_resident_scope_test src/nvm/parallel_trace.cpp tests/concurrency/resident-scope/check.cpp)
        target_link_libraries(neura_resident_scope_test PRIVATE neura_nvm neura_hash)
        neura_target_defaults(neura_resident_scope_test)
        add_test(NAME nvm-internal-resident-scope COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DCHECK=$<TARGET_FILE:neura_resident_scope_test>"
            "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/resident-scope/ordinary.nra"
            "-DUNSUPPORTED=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/resident-scope/unsupported.nra"
            "-DRECURSIVE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/resident-scope/recursive.nra"
            "-DPRESSURE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/resident-scope/heap-pressure.nra"
            "-DPAIR_CONTROLS=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/resident-scope/pair-controls.nra"
            "-DCHANNELS=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/resident-scope/channel-fifo.nra"
            "-DCHANNEL_PAIR=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/resident-scope/channel-pair.nra"
            "-DMIXED_CAPSULES=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/resident-scope/mixed-capsules.nra"
            "-DMANAGED_DISPATCH=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/resident-scope/managed-dispatch.nra"
            "-DTURN_ENDPOINTS=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/resident-scope/turn-endpoints.nra"
            "-DHELPER_BRIDGE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/resident-scope/helper-bridge.nra"
            "-DREADY_SEND=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/resident-scope/ready-send.nra"
            "-DPENDING_TURN=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/resident-scope/pending-turn.nra"
            "-DPENDING_JOIN=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/resident-scope/pending-join.nra"
            "-DWITH_HOST=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/private-heap-permit/live-native-join-cohort.nra"
            "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/resident-scope"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/resident-scope/check.cmake")
        set_tests_properties(nvm-internal-resident-scope PROPERTIES TIMEOUT 120 FIXTURES_REQUIRED stdlib)

        add_test(NAME nvm-internal-resident-reserved-reverse COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DCHECK=$<TARGET_FILE:neura_resident_scope_test>"
            "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/resident-scope/channel-fifo.nra"
            "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/resident-reserved-reverse"
            "-DCHECK_ARG=--reserved-reverse"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/worker-channel-wake/check.cmake")
        set_tests_properties(nvm-internal-resident-reserved-reverse PROPERTIES TIMEOUT 120 FIXTURES_REQUIRED stdlib)

        add_executable(neura_resident_pair_mailbox_test tests/concurrency/resident-pair/check.cpp)
        target_link_libraries(neura_resident_pair_mailbox_test PRIVATE neura_nvm)
        neura_target_defaults(neura_resident_pair_mailbox_test)
        add_test(NAME nvm-internal-resident-pair-mailbox COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DCHECK=$<TARGET_FILE:neura_resident_pair_mailbox_test>"
            "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/resident-scope/ordinary.nra"
            "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/resident-pair-mailbox"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/resident-pair/check.cmake")
        set_tests_properties(nvm-internal-resident-pair-mailbox PROPERTIES TIMEOUT 120 FIXTURES_REQUIRED stdlib)

        add_executable(neura_scalar_write_lease_test tests/concurrency/scalar-write-lease.cpp)
        target_link_libraries(neura_scalar_write_lease_test PRIVATE neura_nvm)
        neura_target_defaults(neura_scalar_write_lease_test)
        add_test(NAME nvm-internal-scalar-write-lease COMMAND ${CMAKE_COMMAND}
            "-DCHECK=$<TARGET_FILE:neura_scalar_write_lease_test>"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/scalar-write-lease.cmake")
        set_tests_properties(nvm-internal-scalar-write-lease PROPERTIES TIMEOUT 20 LABELS nvm-scheduler-diagnostics)

        add_executable(neura_owned_turn_test tests/concurrency/owned-turn/check.cpp)
        target_link_libraries(neura_owned_turn_test PRIVATE neura_nvm)
        neura_target_defaults(neura_owned_turn_test)
        add_test(NAME nvm-internal-owned-turn COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DCHECK=$<TARGET_FILE:neura_owned_turn_test>"
            "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/resident-scope/pending-join.nra"
            "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/owned-turn"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/owned-turn/check.cmake")
        set_tests_properties(nvm-internal-owned-turn PROPERTIES TIMEOUT 120 FIXTURES_REQUIRED stdlib)

        add_executable(neura_scalar_pair_test tests/concurrency/scalar-pair/check.cpp)
        target_link_libraries(neura_scalar_pair_test PRIVATE neura_nvm)
        neura_target_defaults(neura_scalar_pair_test)
        add_test(NAME nvm-scalar-pair COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DCHECK=$<TARGET_FILE:neura_scalar_pair_test>"
            "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/scalar-pair/scoped.nra"
            "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/scalar-pair.nvr"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/scalar-pair/check.cmake")
        set_tests_properties(nvm-scalar-pair PROPERTIES TIMEOUT 120 FIXTURES_REQUIRED stdlib)

        add_executable(neura_resident_fifo_replay_test src/nvm/parallel_trace.cpp
            tests/concurrency/resident-scope/fifo-replay.cpp)
        target_link_libraries(neura_resident_fifo_replay_test PRIVATE neura_nvm neura_hash)
        neura_target_defaults(neura_resident_fifo_replay_test)
        add_test(NAME nvm-resident-fifo-replay COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DCHECK=$<TARGET_FILE:neura_resident_fifo_replay_test>"
            "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/resident-scope/turn-endpoints.nra"
            "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/resident-fifo-replay"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/worker-channel-wake/check.cmake")
        set_tests_properties(nvm-resident-fifo-replay PROPERTIES TIMEOUT 90 FIXTURES_REQUIRED stdlib)

        add_executable(neura_resident_field_pair_test tests/concurrency/resident-scope/field-pair.cpp)
        target_link_libraries(neura_resident_field_pair_test PRIVATE neura_nvm)
        neura_target_defaults(neura_resident_field_pair_test)
        add_test(NAME nvm-resident-field-pair COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DCHECK=$<TARGET_FILE:neura_resident_field_pair_test>"
            "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/resident-scope/field-pair.nra"
            "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/resident-field-pair"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/worker-channel-wake/check.cmake")
        set_tests_properties(nvm-resident-field-pair PROPERTIES TIMEOUT 90 FIXTURES_REQUIRED stdlib
            LABELS nvm-scheduler-diagnostics)

        add_test(NAME nvm-resident-field-window COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DCHECK=$<TARGET_FILE:neura_resident_field_pair_test>"
            "-DCHECK_ARG=--window"
            "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/resident-scope/field-window.nra"
            "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/resident-field-window"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/worker-channel-wake/check.cmake")
        set_tests_properties(nvm-resident-field-window PROPERTIES TIMEOUT 90 FIXTURES_REQUIRED stdlib
            LABELS nvm-scheduler-diagnostics)

        add_test(NAME nvm-resident-retained-field COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DCHECK=$<TARGET_FILE:neura_resident_field_pair_test>"
            "-DCHECK_ARG=--retained"
            "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/resident-scope/retained-field.nra"
            "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/resident-retained-field"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/worker-channel-wake/check.cmake")
        set_tests_properties(nvm-resident-retained-field PROPERTIES TIMEOUT 90 FIXTURES_REQUIRED stdlib
            LABELS nvm-scheduler-diagnostics)

        add_executable(neura_adopted_fifo_replay_test src/nvm/parallel_trace.cpp
            tests/concurrency/resident-scope/adopted-replay.cpp)
        target_link_libraries(neura_adopted_fifo_replay_test PRIVATE neura_nvm neura_hash)
        neura_target_defaults(neura_adopted_fifo_replay_test)
        add_test(NAME nvm-adopted-numeric-fifo-replay COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DCHECK=$<TARGET_FILE:neura_adopted_fifo_replay_test>"
            "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/resident-scope/pair-controls.nra"
            "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/adopted-numeric-fifo-replay"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/worker-channel-wake/check.cmake")
        set_tests_properties(nvm-adopted-numeric-fifo-replay PROPERTIES TIMEOUT 90 FIXTURES_REQUIRED stdlib LABELS nvm-scheduler-diagnostics)

        add_executable(neura_resident_vm_spawn_replay_test
            src/nvm/parallel_trace.cpp tests/concurrency/resident-scope/vm-spawn-replay.cpp)
        target_link_libraries(neura_resident_vm_spawn_replay_test PRIVATE neura_nvm neura_hash)
        neura_target_defaults(neura_resident_vm_spawn_replay_test)
        add_test(NAME nvm-resident-vm-spawn-replay COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DCHECK=$<TARGET_FILE:neura_resident_vm_spawn_replay_test>"
            "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/resident-scope/spawn-terminal-replay.nra"
            "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/resident-vm-spawn-replay"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/worker-channel-wake/check.cmake")
        set_tests_properties(nvm-resident-vm-spawn-replay PROPERTIES TIMEOUT 90 FIXTURES_REQUIRED stdlib)
        add_test(NAME nvm-resident-vm-sibling-replay COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DCHECK=$<TARGET_FILE:neura_resident_vm_spawn_replay_test>"
            "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/resident-scope/sibling-spawn-terminal-replay.nra"
            "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/resident-vm-sibling-replay"
            "-DCHECK_ARG=--siblings"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/worker-channel-wake/check.cmake")
        set_tests_properties(nvm-resident-vm-sibling-replay PROPERTIES TIMEOUT 90 FIXTURES_REQUIRED stdlib)
        add_test(NAME nvm-resident-vm-close-replay COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DCHECK=$<TARGET_FILE:neura_resident_vm_spawn_replay_test>"
            "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/resident-scope/close-replay.nra"
            "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/resident-vm-close-replay"
            "-DCHECK_ARG=--close"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/worker-channel-wake/check.cmake")
        set_tests_properties(nvm-resident-vm-close-replay PROPERTIES TIMEOUT 90 FIXTURES_REQUIRED stdlib)



        add_executable(neura_worker_channel_wake_test tests/concurrency/worker-channel-wake/check.cpp)
        target_link_libraries(neura_worker_channel_wake_test PRIVATE neura_nvm)
        neura_target_defaults(neura_worker_channel_wake_test)
        add_test(NAME nvm-worker-channel-wake COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DCHECK=$<TARGET_FILE:neura_worker_channel_wake_test>"
            "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/worker-channel-wake/transfer.nra"
            "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/worker-channel-wake"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/worker-channel-wake/check.cmake")
        set_tests_properties(nvm-worker-channel-wake PROPERTIES TIMEOUT 120 FIXTURES_REQUIRED stdlib)

        add_executable(neura_channel_claim_replay_test
            src/nvm/parallel_trace.cpp tests/concurrency/worker-channel-wake/claim.cpp)
        target_link_libraries(neura_channel_claim_replay_test PRIVATE neura_nvm neura_hash)
        neura_target_defaults(neura_channel_claim_replay_test)
        add_test(NAME nvm-channel-claim-replay COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DCHECK=$<TARGET_FILE:neura_channel_claim_replay_test>"
            "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/worker-channel-wake/replay.nra"
            "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/channel-claim-replay"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/worker-channel-wake/check.cmake")
        set_tests_properties(nvm-channel-claim-replay PROPERTIES TIMEOUT 120 FIXTURES_REQUIRED stdlib)

        add_executable(neura_observable_channel_stream_test
            src/nvm/parallel_trace.cpp tests/concurrency/observable-stream/check.cpp)
        target_link_libraries(neura_observable_channel_stream_test PRIVATE neura_nvm neura_hash)
        neura_target_defaults(neura_observable_channel_stream_test)
        add_test(NAME nvm-observable-channel-stream COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DCHECK=$<TARGET_FILE:neura_observable_channel_stream_test>"
            "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/observable-stream/ordinary.nra"
            "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/observable-channel-stream"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/worker-channel-wake/check.cmake")
        set_tests_properties(nvm-observable-channel-stream PROPERTIES TIMEOUT 120 FIXTURES_REQUIRED stdlib)

        add_executable(neura_observable_sender_first_test
            src/nvm/parallel_trace.cpp tests/concurrency/observable-stream/sender-first.cpp)
        target_link_libraries(neura_observable_sender_first_test PRIVATE neura_nvm neura_hash)
        neura_target_defaults(neura_observable_sender_first_test)
        add_test(NAME nvm-observable-sender-first COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DCHECK=$<TARGET_FILE:neura_observable_sender_first_test>"
            "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/observable-stream/sender-first.nra"
            "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/observable-sender-first"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/observable-stream/sender-first-cold.cmake")
        set_tests_properties(nvm-observable-sender-first PROPERTIES TIMEOUT 120 FIXTURES_REQUIRED stdlib)

        add_executable(neura_observable_cancel_batch_test
            src/nvm/parallel_trace.cpp tests/concurrency/observable-stream/cancel-batch.cpp)
        target_link_libraries(neura_observable_cancel_batch_test PRIVATE neura_nvm neura_hash)
        neura_target_defaults(neura_observable_cancel_batch_test)
        add_test(NAME nvm-observable-cancel-batch COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DCHECK=$<TARGET_FILE:neura_observable_cancel_batch_test>"
            "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/observable-stream/cancel-batch.nra"
            "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/observable-cancel-batch"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/worker-channel-wake/check.cmake")
        set_tests_properties(nvm-observable-cancel-batch PROPERTIES TIMEOUT 120 FIXTURES_REQUIRED stdlib)

        find_package(Python3 REQUIRED COMPONENTS Interpreter)
        add_executable(neura_observable_scope_deadline_test
            src/nvm/parallel_trace.cpp tests/concurrency/observable-stream/deadline.cpp)
        target_link_libraries(neura_observable_scope_deadline_test PRIVATE neura_nvm neura_hash)
        neura_target_defaults(neura_observable_scope_deadline_test)
        add_test(NAME nvm-observable-scope-deadline COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/observable-stream/deadline.py"
            --neura "$<TARGET_FILE:neura>" --neurac "$<TARGET_FILE:neurac>"
            --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/stdlib"
            --fixtures "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/observable-stream"
            --check "$<TARGET_FILE:neura_observable_scope_deadline_test>"
            --work "${CMAKE_CURRENT_BINARY_DIR}/observable-scope-deadline")
        set_tests_properties(nvm-observable-scope-deadline PROPERTIES TIMEOUT 120 FIXTURES_REQUIRED stdlib)

        add_executable(neura_observable_clock_checkpoint_test
            src/nvm/parallel_trace.cpp tests/concurrency/observable-stream/clock-checkpoint.cpp)
        target_link_libraries(neura_observable_clock_checkpoint_test PRIVATE neura_nvm neura_hash)
        neura_target_defaults(neura_observable_clock_checkpoint_test)
        add_test(NAME nvm-observable-clock-checkpoint COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/observable-stream/deadline.py"
            --clock-restart
            --neura "$<TARGET_FILE:neura>" --neurac "$<TARGET_FILE:neurac>"
            --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/stdlib"
            --fixtures "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/observable-stream"
            --check "$<TARGET_FILE:neura_observable_clock_checkpoint_test>"
            --work "${CMAKE_CURRENT_BINARY_DIR}/observable-clock-checkpoint")
        set_tests_properties(nvm-observable-clock-checkpoint PROPERTIES TIMEOUT 120 FIXTURES_REQUIRED stdlib)

        add_executable(neura_observable_ordinary_async_host_test
            src/nvm/parallel_trace.cpp
            tests/concurrency/observable-stream/async-sleep.cpp)
        target_link_libraries(neura_observable_ordinary_async_host_test PRIVATE neura_nvm neura_hash)
        neura_target_defaults(neura_observable_ordinary_async_host_test)
        add_test(NAME nvm-observable-ordinary-async-host COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/observable-stream/deadline.py"
            --async-sleep
            --neura "$<TARGET_FILE:neura>" --neurac "$<TARGET_FILE:neurac>"
            --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/stdlib"
            --fixtures "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/observable-stream"
            --check "$<TARGET_FILE:neura_observable_ordinary_async_host_test>"
            --work "${CMAKE_CURRENT_BINARY_DIR}/observable-ordinary-async-host")
        set_tests_properties(nvm-observable-ordinary-async-host PROPERTIES TIMEOUT 120 FIXTURES_REQUIRED stdlib)

        add_executable(neura_observable_mixed_async_scope_test
            src/nvm/parallel_trace.cpp tests/concurrency/observable-stream/mixed-async-scope.cpp)
        target_link_libraries(neura_observable_mixed_async_scope_test PRIVATE neura_nvm neura_hash)
        neura_target_defaults(neura_observable_mixed_async_scope_test)
        add_test(NAME nvm-observable-mixed-async-scope COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/observable-stream/deadline.py"
            --mixed-async
            --neura "$<TARGET_FILE:neura>" --neurac "$<TARGET_FILE:neurac>"
            --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/stdlib"
            --fixtures "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/observable-stream"
            --check "$<TARGET_FILE:neura_observable_mixed_async_scope_test>"
            --work "${CMAKE_CURRENT_BINARY_DIR}/observable-mixed-async-scope")
        set_tests_properties(nvm-observable-mixed-async-scope PROPERTIES TIMEOUT 120 FIXTURES_REQUIRED stdlib)

        add_executable(neura_observable_cancellable_host_choice_test
            src/nvm/parallel_trace.cpp tests/concurrency/observable-stream/cancellable-host-choice.cpp)
        target_link_libraries(neura_observable_cancellable_host_choice_test PRIVATE neura_nvm neura_hash)
        neura_target_defaults(neura_observable_cancellable_host_choice_test)
        add_test(NAME nvm-observable-cancellable-host-choice COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/observable-stream/deadline.py"
            --cancellable-choice
            --neura "$<TARGET_FILE:neura>" --neurac "$<TARGET_FILE:neurac>"
            --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/stdlib"
            --fixtures "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/observable-stream"
            --check "$<TARGET_FILE:neura_observable_cancellable_host_choice_test>"
            --work "${CMAKE_CURRENT_BINARY_DIR}/observable-cancellable-host-choice")
        set_tests_properties(nvm-observable-cancellable-host-choice PROPERTIES TIMEOUT 120 FIXTURES_REQUIRED stdlib)

        add_executable(neura_worker_join_completion_test
            src/nvm/parallel_trace.cpp tests/concurrency/worker-join-completion/check.cpp)
        target_link_libraries(neura_worker_join_completion_test PRIVATE neura_nvm neura_hash)
        neura_target_defaults(neura_worker_join_completion_test)
        add_test(NAME nvm-worker-join-completion COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DCHECK=$<TARGET_FILE:neura_worker_join_completion_test>"
            "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/worker-join-completion/scope.nra"
            "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/worker-join-completion"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/worker-join-completion/check.cmake")
        set_tests_properties(nvm-worker-join-completion PROPERTIES TIMEOUT 120 FIXTURES_REQUIRED stdlib)

        add_executable(neura_task_heap_permit_test tests/concurrency/private-heap-permit/check.cpp)
        target_link_libraries(neura_task_heap_permit_test PRIVATE neura_nvm)
        neura_target_defaults(neura_task_heap_permit_test)
        add_test(NAME nvm-private-heap-permit COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DCHECK=$<TARGET_FILE:neura_task_heap_permit_test>"
            "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/private-heap-permit/regions.nra"
            "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/private-heap-permit.nvr"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/private-heap-permit/check.cmake")
        set_tests_properties(nvm-private-heap-permit PROPERTIES TIMEOUT 120 FIXTURES_REQUIRED stdlib)

        add_executable(neura_copied_private_read_test tests/concurrency/private-heap-permit/copied-read.cpp)
        target_link_libraries(neura_copied_private_read_test PRIVATE neura_nvm)
        neura_target_defaults(neura_copied_private_read_test)
        add_test(NAME nvm-copied-private-read COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DCHECK=$<TARGET_FILE:neura_copied_private_read_test>"
            "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/private-heap-permit/copied-read.nra"
            "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/copied-private-read"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/private-heap-permit/check.cmake")
        set_tests_properties(nvm-copied-private-read PROPERTIES TIMEOUT 120 FIXTURES_REQUIRED stdlib)

        add_executable(neura_native_object_write_test tests/concurrency/private-heap-permit/native-object-write.cpp)
        target_link_libraries(neura_native_object_write_test PRIVATE neura_nvm)
        neura_target_defaults(neura_native_object_write_test)
        add_test(NAME nvm-native-ordinary-object-write COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DCHECK=$<TARGET_FILE:neura_native_object_write_test>"
            "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/private-heap-permit/native-object-write.nra"
            "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/native-object-write"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/worker-channel-wake/check.cmake")
        set_tests_properties(nvm-native-ordinary-object-write PROPERTIES TIMEOUT 90 FIXTURES_REQUIRED stdlib
            LABELS nvm-scheduler-diagnostics)

        add_test(NAME nvm-native-ordinary-object-cohort COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DCHECK=$<TARGET_FILE:neura_native_object_write_test>"
            "-DCHECK_ARG=--cohort"
            "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/private-heap-permit/native-object-cohort.nra"
            "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/native-object-cohort"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/worker-channel-wake/check.cmake")
        set_tests_properties(nvm-native-ordinary-object-cohort PROPERTIES TIMEOUT 90 FIXTURES_REQUIRED stdlib
            LABELS nvm-scheduler-diagnostics)

        add_test(NAME nvm-native-ordinary-object-bounded-turn COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DCHECK=$<TARGET_FILE:neura_native_object_write_test>"
            "-DCHECK_ARG=--bounded-turn"
            "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/private-heap-permit/native-object-bounded-turn.nra"
            "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/native-object-bounded-turn"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/worker-channel-wake/check.cmake")
        set_tests_properties(nvm-native-ordinary-object-bounded-turn PROPERTIES TIMEOUT 90 FIXTURES_REQUIRED stdlib
            LABELS nvm-scheduler-diagnostics)

        add_test(NAME nvm-native-ordinary-object-field-list COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DCHECK=$<TARGET_FILE:neura_native_object_write_test>"
            "-DCHECK_ARG=--field-list"
            "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/private-heap-permit/native-object-field-list.nra"
            "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/native-object-field-list"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/worker-channel-wake/check.cmake")
        set_tests_properties(nvm-native-ordinary-object-field-list PROPERTIES TIMEOUT 90 FIXTURES_REQUIRED stdlib
            LABELS nvm-scheduler-diagnostics)

        add_test(NAME nvm-native-ordinary-two-backings COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DCHECK=$<TARGET_FILE:neura_native_object_write_test>"
            "-DCHECK_ARG=--two-backing"
            "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/private-heap-permit/native-object-two-backing.nra"
            "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/native-object-two-backing"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/worker-channel-wake/check.cmake")
        set_tests_properties(nvm-native-ordinary-two-backings PROPERTIES TIMEOUT 90 FIXTURES_REQUIRED stdlib
            LABELS nvm-scheduler-diagnostics)

        add_test(NAME nvm-native-ordinary-worker-prefix COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DCHECK=$<TARGET_FILE:neura_native_object_write_test>"
            "-DCHECK_ARG=--worker-prefix"
            "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/private-heap-permit/native-object-worker-prefix.nra"
            "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/native-object-worker-prefix"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/worker-channel-wake/check.cmake")
        set_tests_properties(nvm-native-ordinary-worker-prefix PROPERTIES TIMEOUT 90 FIXTURES_REQUIRED stdlib
            LABELS nvm-scheduler-diagnostics)

        add_test(NAME nvm-native-ordinary-worker-snapshot COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DCHECK=$<TARGET_FILE:neura_native_object_write_test>"
            "-DCHECK_ARG=--worker-snapshot"
            "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/private-heap-permit/native-object-worker-snapshot.nra"
            "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/native-object-worker-snapshot"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/worker-channel-wake/check.cmake")
        set_tests_properties(nvm-native-ordinary-worker-snapshot PROPERTIES TIMEOUT 90 FIXTURES_REQUIRED stdlib
            LABELS nvm-scheduler-diagnostics)

        add_executable(neura_writer_v5_encoding_test
            tests/concurrency/private-heap-permit/writer-v5-encoding.cpp src/nvm/parallel_trace.cpp)
        target_link_libraries(neura_writer_v5_encoding_test PRIVATE neura_nvr neura_hash)
        neura_target_defaults(neura_writer_v5_encoding_test)
        add_test(NAME nvm-private-writer-v5-encoding COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DCHECK=$<TARGET_FILE:neura_writer_v5_encoding_test>"
            "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/private-heap-permit/native-object-worker-snapshot.nra"
            "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/private-writer-v5-encoding"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/worker-channel-wake/check.cmake")
        set_tests_properties(nvm-private-writer-v5-encoding PROPERTIES TIMEOUT 90 FIXTURES_REQUIRED stdlib
            LABELS nvm-scheduler-diagnostics)

        add_executable(neura_reference_field_fence_test
            tests/concurrency/private-heap-permit/reference-field-fence.cpp src/nvm/parallel_trace.cpp)
        target_link_libraries(neura_reference_field_fence_test PRIVATE neura_nvm neura_hash)
        neura_target_defaults(neura_reference_field_fence_test)
        add_test(NAME nvm-private-reference-field-fence COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DCHECK=$<TARGET_FILE:neura_reference_field_fence_test>"
            "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/private-heap-permit/reference-field-fence.nra"
            "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/private-reference-field-fence"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/worker-channel-wake/check.cmake")
        set_tests_properties(nvm-private-reference-field-fence PROPERTIES TIMEOUT 90 FIXTURES_REQUIRED stdlib
            LABELS nvm-scheduler-diagnostics)

        add_executable(neura_native_writer_provenance_test
            tests/concurrency/private-heap-permit/native-writer-provenance.cpp src/nvm/parallel_trace.cpp)
        target_link_libraries(neura_native_writer_provenance_test PRIVATE neura_nvm)
        neura_target_defaults(neura_native_writer_provenance_test)
        add_test(NAME nvm-private-native-writer-provenance COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DCHECK=$<TARGET_FILE:neura_native_writer_provenance_test>"
            "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/private-heap-permit/native-object-worker-snapshot.nra"
            "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/native-writer-provenance"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/worker-channel-wake/check.cmake")
        set_tests_properties(nvm-private-native-writer-provenance PROPERTIES TIMEOUT 120 FIXTURES_REQUIRED stdlib
            LABELS nvm-scheduler-diagnostics)

        add_executable(neura_writer_whole_timeline_test
            tests/concurrency/private-heap-permit/writer-whole-timeline.cpp src/nvm/parallel_trace.cpp)
        target_link_libraries(neura_writer_whole_timeline_test PRIVATE neura_nvm neura_hash)
        neura_target_defaults(neura_writer_whole_timeline_test)
        add_test(NAME nvm-private-writer-whole-timeline COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DCHECK=$<TARGET_FILE:neura_writer_whole_timeline_test>"
            "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/private-heap-permit/native-object-worker-snapshot.nra"
            "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/native-writer-whole-timeline"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/worker-channel-wake/check.cmake")
        set_tests_properties(nvm-private-writer-whole-timeline PROPERTIES TIMEOUT 120 FIXTURES_REQUIRED stdlib
            LABELS nvm-scheduler-diagnostics)

        add_test(NAME nvm-private-writer-two-wave-timeline COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DCHECK=$<TARGET_FILE:neura_writer_whole_timeline_test>"
            "-DCHECK_ARG=--two"
            "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/private-heap-permit/native-object-worker-snapshot.nra"
            "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/native-writer-two-wave-timeline"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/worker-channel-wake/check.cmake")
        set_tests_properties(nvm-private-writer-two-wave-timeline PROPERTIES TIMEOUT 120 FIXTURES_REQUIRED stdlib
            LABELS nvm-scheduler-diagnostics)

        add_test(NAME nvm-private-writer-width-four-timeline COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DCHECK=$<TARGET_FILE:neura_writer_whole_timeline_test>"
            "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/private-heap-permit/native-writer-width-four.nra"
            "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/native-writer-width-four-timeline"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/private-heap-permit/writer-width-four-cold.cmake")
        set_tests_properties(nvm-private-writer-width-four-timeline PROPERTIES TIMEOUT 120 FIXTURES_REQUIRED stdlib
            LABELS nvm-scheduler-diagnostics)

        add_executable(neura_live_private_read_test tests/concurrency/private-heap-permit/live-read.cpp src/nvm/parallel_trace.cpp)
        target_link_libraries(neura_live_private_read_test PRIVATE neura_nvm neura_hash)
        neura_target_defaults(neura_live_private_read_test)
        add_test(NAME nvm-live-private-read COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DCHECK=$<TARGET_FILE:neura_live_private_read_test>"
            "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/private-heap-permit/live-read.nra"
            "-DGC_SOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/private-heap-permit/live-read-gc.nra"
            "-DWRITE_SOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/private-heap-permit/live-write.nra"
            "-DSCALAR_CANCEL_SOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/private-heap-permit/live-scalar-cancel.nra"
            "-DSCALAR_WIDTH_SOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/private-heap-permit/live-scalar-wide.nra"
            "-DNATIVE_JOIN_PARK_SOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/private-heap-permit/live-native-join-park.nra"
            "-DNATIVE_JOIN_COHORT_SOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/private-heap-permit/live-native-join-cohort.nra"
            "-DPREPARED_SPAWN_SOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/private-heap-permit/prepared-spawn.nra"
            "-DPREPARED_SPAWN_COHORT_SOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/private-heap-permit/prepared-spawn-peer-cohort.nra"
            "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/live-private-read"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/private-heap-permit/check.cmake")
        set_tests_properties(nvm-live-private-read PROPERTIES TIMEOUT 120 FIXTURES_REQUIRED stdlib)

        add_test(NAME nvm-resident-channel-replay COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DCHECK=$<TARGET_FILE:neura_live_private_read_test>"
            "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/private-heap-permit/live-scalar-replay.nra"
            "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/resident-channel-replay"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/private-heap-permit/resident-replay.cmake")
        set_tests_properties(nvm-resident-channel-replay PROPERTIES TIMEOUT 90 FIXTURES_REQUIRED stdlib)

        add_test(NAME nvm-resident-observable-stream COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DCHECK=$<TARGET_FILE:neura_live_private_read_test>"
            "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/private-heap-permit/live-scalar-replay.nra"
            "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/resident-observable-stream"
            -DOBSERVABLE_PROFILE=ON
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/private-heap-permit/resident-replay.cmake")
        set_tests_properties(nvm-resident-observable-stream PROPERTIES TIMEOUT 90 FIXTURES_REQUIRED stdlib)

        add_test(NAME nvm-resident-host-replay COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DCHECK=$<TARGET_FILE:neura_live_private_read_test>"
            "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/private-heap-permit/live-scalar-host-replay.nra"
            "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/resident-host-replay"
            -DHOST_PROFILE=ON
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/private-heap-permit/resident-replay.cmake")
        set_tests_properties(nvm-resident-host-replay PROPERTIES TIMEOUT 90 FIXTURES_REQUIRED stdlib)

        add_executable(neura_copied_private_write_test tests/concurrency/private-heap-permit/copied-write.cpp)
        target_link_libraries(neura_copied_private_write_test PRIVATE neura_nvm)
        neura_target_defaults(neura_copied_private_write_test)
        add_test(NAME nvm-copied-private-write COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DCHECK=$<TARGET_FILE:neura_copied_private_write_test>"
            "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/private-heap-permit/copied-write.nra"
            "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/copied-private-write"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/private-heap-permit/check.cmake")
        set_tests_properties(nvm-copied-private-write PROPERTIES TIMEOUT 120 FIXTURES_REQUIRED stdlib)

        add_executable(neura_worker_region_arena_test tests/concurrency/worker-region-arena/check.cpp)
        target_link_libraries(neura_worker_region_arena_test PRIVATE neura_nvm)
        neura_target_defaults(neura_worker_region_arena_test)
        add_test(NAME nvm-worker-region-arena COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DCHECK=$<TARGET_FILE:neura_worker_region_arena_test>"
            "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/worker-region-arena/arena.nra"
            "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/worker-region-arena"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/private-heap-permit/check.cmake")
        set_tests_properties(nvm-worker-region-arena PROPERTIES TIMEOUT 120 FIXTURES_REQUIRED stdlib)

        add_test(NAME nvm-worker-wide-arena COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DCHECK=$<TARGET_FILE:neura_worker_region_arena_test>"
            "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/worker-region-arena/wide.nra"
            "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/worker-wide-arena"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/private-heap-permit/check.cmake")
        set_tests_properties(nvm-worker-wide-arena PROPERTIES TIMEOUT 120 FIXTURES_REQUIRED stdlib)

        add_executable(neura_worker_wide_rollback_test tests/concurrency/worker-region-arena/fault.cpp)
        target_include_directories(neura_worker_wide_rollback_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_link_libraries(neura_worker_wide_rollback_test PRIVATE Threads::Threads)
        neura_target_defaults(neura_worker_wide_rollback_test)
        add_test(NAME nvm-worker-wide-rollback COMMAND neura_worker_wide_rollback_test)

        add_executable(neura_escrow_root_test tests/concurrency/escrow-roots/check.cpp)
        target_link_libraries(neura_escrow_root_test PRIVATE neura_nvm)
        neura_target_defaults(neura_escrow_root_test)
        add_test(NAME nvm-escrow-root-packets COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DCHECK=$<TARGET_FILE:neura_escrow_root_test>"
            "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/escrow-roots/live.nra"
            "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/escrow-root-packets"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/private-heap-permit/check.cmake")
        set_tests_properties(nvm-escrow-root-packets PROPERTIES TIMEOUT 120 FIXTURES_REQUIRED stdlib)

        add_executable(neura_ordinary_escrow_gc_test tests/concurrency/ordinary-escrow-gc/check.cpp)
        target_link_libraries(neura_ordinary_escrow_gc_test PRIVATE neura_nvm)
        neura_target_defaults(neura_ordinary_escrow_gc_test)
        add_test(NAME nvm-ordinary-escrow-gc COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DCHECK=$<TARGET_FILE:neura_ordinary_escrow_gc_test>"
            "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/ordinary-escrow-gc/pressure.nra"
            "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/ordinary-escrow-gc"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/private-heap-permit/check.cmake")
        set_tests_properties(nvm-ordinary-escrow-gc PROPERTIES TIMEOUT 120 FIXTURES_REQUIRED stdlib)
        add_test(NAME nvm-resident-escrow-safepoint COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DCHECK=$<TARGET_FILE:neura_ordinary_escrow_gc_test>"
            "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/ordinary-escrow-gc/pressure-resident.nra"
            "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/resident-escrow-gc"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/ordinary-escrow-gc/resident.cmake")
        set_tests_properties(nvm-resident-escrow-safepoint PROPERTIES TIMEOUT 120 FIXTURES_REQUIRED stdlib)
        foreach(resident_width 4 8)
            add_test(NAME nvm-resident-escrow-safepoint-${resident_width} COMMAND ${CMAKE_COMMAND}
                "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
                "-DCHECK=$<TARGET_FILE:neura_ordinary_escrow_gc_test>"
                "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/ordinary-escrow-gc/pressure-resident-wide.nra"
                "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/resident-escrow-gc-${resident_width}"
                "-DPROBE_WIDTH=${resident_width}"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/ordinary-escrow-gc/resident.cmake")
            set_tests_properties(nvm-resident-escrow-safepoint-${resident_width}
                PROPERTIES TIMEOUT 120 FIXTURES_REQUIRED stdlib)
        endforeach()
        add_test(NAME nvm-wide-ordinary-escrow-gc COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DCHECK=$<TARGET_FILE:neura_ordinary_escrow_gc_test>"
            "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/ordinary-escrow-gc/pressure-wide.nra"
            "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/wide-ordinary-escrow-gc"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/ordinary-escrow-gc/wide.cmake")
        set_tests_properties(nvm-wide-ordinary-escrow-gc PROPERTIES TIMEOUT 120 FIXTURES_REQUIRED stdlib)
    endif()

    add_executable(neura_channel_replay_tests src/nvm/parallel_workers.cpp
        src/nvm/parallel_trace.cpp tests/model/parallel_channel_replay.cpp)
    target_include_directories(neura_channel_replay_tests PRIVATE src)
    target_link_libraries(neura_channel_replay_tests PRIVATE Threads::Threads)
    neura_target_defaults(neura_channel_replay_tests)
    add_test(NAME nvm-internal-channel-replay COMMAND neura_channel_replay_tests)
    set_tests_properties(nvm-internal-channel-replay PROPERTIES TIMEOUT 30)

    add_executable(neura_blocking_pool_tests
        src/nvm/blocking_pool.cpp
        src/nvm/environment.cpp
        src/nvm/pending_requests.cpp
        tests/backend/blocking_pool_tests.cpp)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        target_sources(neura_blocking_pool_tests PRIVATE src/nvm/reactor_wakeup.cpp)
    endif()
    target_include_directories(neura_blocking_pool_tests PRIVATE src)
    target_link_libraries(neura_blocking_pool_tests PRIVATE Threads::Threads)
    if(WIN32)
        target_link_libraries(neura_blocking_pool_tests PRIVATE ws2_32)
    endif()
    neura_target_defaults(neura_blocking_pool_tests)
    add_test(NAME nvm-blocking-pool COMMAND neura_blocking_pool_tests)
    set_tests_properties(nvm-blocking-pool PROPERTIES TIMEOUT 15)

    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND TARGET neura_sqlite3)
        add_executable(neura_private_sqlite_lookup_tests
            src/nvm/blocking_pool.cpp src/nvm/reactor_wakeup.cpp src/server/private_sqlite_lookup.cpp
            src/server/worker_messages.cpp tests/server/private_sqlite_lookup_tests.cpp)
        target_include_directories(neura_private_sqlite_lookup_tests PRIVATE src)
        target_link_libraries(neura_private_sqlite_lookup_tests PRIVATE neura_hash neura_sqlite3
            neura_nvr neura_platform neura_server_worker_wire Threads::Threads)
        neura_target_defaults(neura_private_sqlite_lookup_tests)
        add_test(NAME server-private-sqlite-lookup COMMAND neura_private_sqlite_lookup_tests)
        set_tests_properties(server-private-sqlite-lookup PROPERTIES TIMEOUT 15)
    endif()
endif()

if(BUILD_TESTING AND NEURA_SDK)
    add_executable(neura_wait_source_tests
        src/nvm/environment.cpp
        src/nvm/pending_requests.cpp
        tests/backend/wait_source_tests.cpp)
    target_include_directories(neura_wait_source_tests PRIVATE src)
    if(NOT EMSCRIPTEN)
        find_package(Threads REQUIRED)
        target_link_libraries(neura_wait_source_tests PRIVATE Threads::Threads)
    endif()
    neura_target_defaults(neura_wait_source_tests)
    add_test(NAME nvm-wait-source COMMAND neura_wait_source_tests)
    set_tests_properties(nvm-wait-source PROPERTIES TIMEOUT 10)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        # Exercise both explicit selections as well as the Linux default.
        add_test(NAME nvm-wait-source-poll COMMAND neura_wait_source_tests)
        set_tests_properties(nvm-wait-source-poll PROPERTIES TIMEOUT 10 ENVIRONMENT "NEURA_IO_BACKEND=poll")
        add_test(NAME nvm-wait-source-epoll COMMAND neura_wait_source_tests)
        set_tests_properties(nvm-wait-source-epoll PROPERTIES TIMEOUT 10 ENVIRONMENT "NEURA_IO_BACKEND=epoll")
        # Without io_uring the same waits check the documented fallback to poll(2).
        add_test(NAME nvm-wait-source-io-uring COMMAND neura_wait_source_tests)
        set_tests_properties(nvm-wait-source-io-uring PROPERTIES TIMEOUT 10 ENVIRONMENT "NEURA_IO_BACKEND=io_uring")
    endif()

    add_executable(neura_worker_wire_tests tests/server/worker_wire_tests.cpp)
    target_link_libraries(neura_worker_wire_tests PRIVATE neura_server_worker_wire)
    neura_target_defaults(neura_worker_wire_tests)
    add_test(NAME server-worker-wire COMMAND neura_worker_wire_tests)

    if(TARGET neura_server_worker)
        add_executable(neura_worker_channel_tests tests/server/worker_channel_tests.cpp)
        target_link_libraries(neura_worker_channel_tests PRIVATE neura_server_worker Threads::Threads)
        neura_target_defaults(neura_worker_channel_tests)
        add_test(NAME server-worker-channel COMMAND neura_worker_channel_tests)
        set_tests_properties(server-worker-channel PROPERTIES TIMEOUT 60)

        if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
            add_executable(neura_worker_arena_tests tests/server/worker_arena_tests.cpp src/server/worker_arena.cpp)
            target_include_directories(neura_worker_arena_tests PRIVATE src)
            target_link_libraries(neura_worker_arena_tests PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
            neura_target_defaults(neura_worker_arena_tests)
            add_test(NAME server-worker-arena COMMAND neura_worker_arena_tests)
            set_tests_properties(server-worker-arena PROPERTIES TIMEOUT 60)

            # Loads the runtime library as it ships and moves its segments. The
            # flag says whether the library has the layout made for that.
            add_executable(neura_huge_segments_tests tests/server/huge_segments_tests.cpp src/server/huge_segments.cpp)
            target_include_directories(neura_huge_segments_tests PRIVATE src)
            target_link_libraries(neura_huge_segments_tests PRIVATE ${CMAKE_DL_LIBS})
            add_dependencies(neura_huge_segments_tests neura_core_library)
            neura_target_defaults(neura_huge_segments_tests)
            add_test(NAME server-huge-segments COMMAND neura_huge_segments_tests
                "$<TARGET_FILE:neura_core_library>" "$<BOOL:${NEURA_HUGE_SEGMENTS}>")
            set_tests_properties(server-huge-segments PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77)
        endif()

        add_executable(neura_request_dispatcher_tests tests/server/request_dispatcher_tests.cpp)
        target_link_libraries(neura_request_dispatcher_tests PRIVATE neura_nvm Threads::Threads)
        neura_target_defaults(neura_request_dispatcher_tests)
        add_test(NAME server-request-dispatcher COMMAND neura_request_dispatcher_tests)
        set_tests_properties(server-request-dispatcher PROPERTIES TIMEOUT 30)

        add_executable(neura_slot_pool_tests tests/server/slot_pool_tests.cpp)
        target_include_directories(neura_slot_pool_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_link_libraries(neura_slot_pool_tests PRIVATE Threads::Threads)
        neura_target_defaults(neura_slot_pool_tests)
        add_test(NAME server-slot-pool COMMAND neura_slot_pool_tests)
        set_tests_properties(server-slot-pool PROPERTIES TIMEOUT 60)

        add_executable(neura_runner_diagnostics_tests tests/server/runner_diagnostics_tests.cpp)
        target_link_libraries(neura_runner_diagnostics_tests PRIVATE neura_runner Threads::Threads)
        neura_target_defaults(neura_runner_diagnostics_tests)
        add_test(NAME server-runner-diagnostics COMMAND neura_runner_diagnostics_tests)
        set_tests_properties(server-runner-diagnostics PROPERTIES TIMEOUT 30)

        add_executable(neura_request_execution_tests tests/server/request_execution_tests.cpp)
        target_link_libraries(neura_request_execution_tests PRIVATE neura_server_worker neura_runner neura_nvm Threads::Threads)
        neura_target_defaults(neura_request_execution_tests)
        add_test(NAME server-request-execution COMMAND neura_request_execution_tests)
        set_tests_properties(server-request-execution PROPERTIES TIMEOUT 30)

        add_executable(neura_worker_mux_tests tests/server/worker_mux_tests.cpp)
        target_link_libraries(neura_worker_mux_tests PRIVATE neura_server_worker neura_nvm Threads::Threads)
        neura_target_defaults(neura_worker_mux_tests)
        add_test(NAME server-worker-mux COMMAND neura_worker_mux_tests)
        set_tests_properties(server-worker-mux PROPERTIES TIMEOUT 30)

        add_executable(neura_scoped_lookup_profile_tests tests/server/scoped_lookup_profile_tests.cpp)
        target_link_libraries(neura_scoped_lookup_profile_tests PRIVATE neura_server_worker neura_nvm Threads::Threads)
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND TARGET neura_sqlite3)
            target_sources(neura_scoped_lookup_profile_tests PRIVATE src/server/private_sqlite_lookup.cpp)
            target_compile_definitions(neura_scoped_lookup_profile_tests PRIVATE NEURA_PRIVATE_LOOKUP_BRIDGE)
            target_link_libraries(neura_scoped_lookup_profile_tests PRIVATE neura_server_listeners neura_server_http neura_hash neura_sqlite3)
        endif()
        neura_target_defaults(neura_scoped_lookup_profile_tests)
        if(NEURA_CONFINED_SANITIZER)
            neura_confined_sanitizer(neura_scoped_lookup_profile_tests)
            add_executable(neura_confined_sanitizer_tests tests/server/confined_sanitizer_test.cpp)
            neura_target_defaults(neura_confined_sanitizer_tests)
            neura_confined_sanitizer(neura_confined_sanitizer_tests)
            add_test(NAME server-confined-sanitizer COMMAND neura_confined_sanitizer_tests)
            set_tests_properties(server-confined-sanitizer PROPERTIES TIMEOUT 60)
        endif()
        add_test(NAME server-private-scoped-lookup-profile COMMAND neura_scoped_lookup_profile_tests)
        set_tests_properties(server-private-scoped-lookup-profile PROPERTIES TIMEOUT 15 LABELS nvm-scheduler-diagnostics)

        if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
            add_executable(neura_worker_mux_socket_tests tests/server/worker_mux_socket_tests.cpp)
            target_link_libraries(neura_worker_mux_socket_tests PRIVATE neura_server_worker neura_nvm Threads::Threads)
            neura_target_defaults(neura_worker_mux_socket_tests)
            add_test(NAME server-worker-mux-socket COMMAND neura_worker_mux_socket_tests)
            set_tests_properties(server-worker-mux-socket PROPERTIES TIMEOUT 30)

            add_executable(neura_worker_mux_loop_tests tests/server/worker_mux_loop_tests.cpp)
            target_link_libraries(neura_worker_mux_loop_tests PRIVATE neura_server_worker neura_server_http
                neura_nvm Threads::Threads)
            neura_target_defaults(neura_worker_mux_loop_tests)
            if(NEURA_CONFINED_SANITIZER)
                neura_confined_sanitizer(neura_worker_mux_loop_tests)
            endif()
            add_test(NAME server-worker-mux-loop COMMAND neura_worker_mux_loop_tests)
            set_tests_properties(server-worker-mux-loop PROPERTIES TIMEOUT 30)

            add_executable(neura_service_replay_tests src/server/service_replay.cpp
                src/nvm/parallel_trace.cpp tests/server/service_replay_tests.cpp)
            target_link_libraries(neura_service_replay_tests PRIVATE neura_server_worker
                neura_nvm neura_hash Threads::Threads)
            target_include_directories(neura_service_replay_tests PRIVATE src)
            neura_target_defaults(neura_service_replay_tests)
            add_test(NAME server-mux-service-replay COMMAND ${CMAKE_COMMAND}
                "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
                "-DREPLAY_TEST=$<TARGET_FILE:neura_service_replay_tests>"
                "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures/mux-bodyless-app.nra"
                "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/server-mux-service-replay"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/service_replay.cmake")
            set_tests_properties(server-mux-service-replay PROPERTIES TIMEOUT 90 FIXTURES_REQUIRED stdlib)
            add_executable(neura_initialized_app_seed_tests tests/server/initialized_app_seed_tests.cpp)
            target_include_directories(neura_initialized_app_seed_tests PRIVATE src)
            target_link_libraries(neura_initialized_app_seed_tests PRIVATE neura_nvm neura_hash Threads::Threads)
            neura_target_defaults(neura_initialized_app_seed_tests)
            add_executable(neura_initialized_app_record_tests tests/server/initialized_app_record_tests.cpp)
            target_include_directories(neura_initialized_app_record_tests PRIVATE src)
            target_link_libraries(neura_initialized_app_record_tests PRIVATE neura_nvm neura_hash Threads::Threads)
            neura_target_defaults(neura_initialized_app_record_tests)

            add_executable(neura_versioned_app_root_tests tests/server/versioned_app_root_tests.cpp src/nvm/reactor_wakeup.cpp)
            target_include_directories(neura_versioned_app_root_tests PRIVATE src)
            target_link_libraries(neura_versioned_app_root_tests PRIVATE neura_nvm Threads::Threads)
            neura_target_defaults(neura_versioned_app_root_tests)

            add_executable(neura_scoped_heap_app_tests tests/server/scoped_heap_app_tests.cpp)
            if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
                target_sources(neura_scoped_heap_app_tests PRIVATE src/nvm/reactor_wakeup.cpp)
            endif()
            target_include_directories(neura_scoped_heap_app_tests PRIVATE src)
            target_link_libraries(neura_scoped_heap_app_tests PRIVATE neura_nvm Threads::Threads)
            neura_target_defaults(neura_scoped_heap_app_tests)

            add_executable(neura_scoped_app_replay_tests tests/server/scoped_app_replay_tests.cpp
                src/server/scoped_app_replay.cpp src/nvm/parallel_trace.cpp)
            target_include_directories(neura_scoped_app_replay_tests PRIVATE src)
            target_link_libraries(neura_scoped_app_replay_tests PRIVATE neura_nvm neura_hash Threads::Threads)
            neura_target_defaults(neura_scoped_app_replay_tests)

            add_executable(neura_dynamic_scoped_app_host tests/server/dynamic_scoped_app_host.cpp)
            target_include_directories(neura_dynamic_scoped_app_host PRIVATE src)
            target_link_libraries(neura_dynamic_scoped_app_host PRIVATE neura_server_worker neura_server_listeners
                neura_server_http neura_nvm Threads::Threads)
            neura_target_defaults(neura_dynamic_scoped_app_host)

            add_executable(neura_prepared_scoped_app_host tests/server/prepared_scoped_app_host.cpp)
            target_include_directories(neura_prepared_scoped_app_host PRIVATE src)
            target_link_libraries(neura_prepared_scoped_app_host PRIVATE neura_server_worker neura_server_http
                neura_nvm Threads::Threads)
            neura_target_defaults(neura_prepared_scoped_app_host)

            add_executable(neura_prepared_scoped_stream tests/server/prepared_scoped_stream.cpp)
            add_test(NAME server-scoped-ingress-credit-contract COMMAND neura_prepared_scoped_stream --ingress-credit-contract)
            set_tests_properties(server-scoped-ingress-credit-contract PROPERTIES TIMEOUT 15 LABELS nvm-scheduler-diagnostics)
            target_link_libraries(neura_prepared_scoped_stream PRIVATE neura_server_worker neura_server_http
                neura_nvm neura_hash Threads::Threads)
            neura_target_defaults(neura_prepared_scoped_stream)

            add_executable(neura_scoped_stream_loopback tests/server/scoped_stream_loopback.cpp)
            target_link_libraries(neura_scoped_stream_loopback PRIVATE neura_server_worker neura_server_http
                neura_nvm Threads::Threads)
            neura_target_defaults(neura_scoped_stream_loopback)

            add_executable(neura_prepared_outbound_stream tests/server/prepared_stream_fixture.cpp)
            target_link_libraries(neura_prepared_outbound_stream PRIVATE neura_server_worker neura_server_http
                neura_nvm neura_hash Threads::Threads)
            neura_target_defaults(neura_prepared_outbound_stream)

            add_executable(neura_prepared_scoped_embedding tests/server/prepared_scoped_embedding.cpp)
            target_include_directories(neura_prepared_scoped_embedding PRIVATE src)
            target_link_libraries(neura_prepared_scoped_embedding PRIVATE neura_server_worker neura_server_http
                neura_nvm neura_hash Threads::Threads)
            neura_target_defaults(neura_prepared_scoped_embedding)

            add_executable(neura_prepared_scoped_replay tests/server/prepared_scoped_replay.cpp
                src/nvm/parallel_trace.cpp)
            target_include_directories(neura_prepared_scoped_replay PRIVATE src)
            target_link_libraries(neura_prepared_scoped_replay PRIVATE neura_server_worker neura_nvm neura_hash Threads::Threads)
            neura_target_defaults(neura_prepared_scoped_replay)

            if(NEURA_CONFINED_SANITIZER)
                neura_confined_sanitizer(neura_prepared_scoped_app_host)
                neura_confined_sanitizer(neura_prepared_scoped_stream)
                neura_confined_sanitizer(neura_prepared_outbound_stream)
                neura_confined_sanitizer(neura_prepared_scoped_embedding)
                neura_confined_sanitizer(neura_prepared_scoped_replay)
            endif()
        endif()

        # Seeded mutation fuzzing of the server's decoders of untrusted bytes
        # (tests/fuzz/README.md): worker frames, worker message bodies and the
        # HTTP/1 request decoder, a fixed seed and iteration count each.
        add_executable(neura_server_decoder_fuzz tests/fuzz/server_decoder_fuzz.cpp src/server/http_wire.cpp)
        target_link_libraries(neura_server_decoder_fuzz PRIVATE neura_server_worker Threads::Threads)
        target_include_directories(neura_server_decoder_fuzz PRIVATE src)
        neura_target_defaults(neura_server_decoder_fuzz)
        add_test(NAME server-decoder-fuzz-worker-wire COMMAND neura_server_decoder_fuzz run worker-wire --seed 1 --iterations 50000)
        add_test(NAME server-decoder-fuzz-worker-messages COMMAND neura_server_decoder_fuzz run worker-messages --seed 1 --iterations 100000)
        add_test(NAME server-decoder-fuzz-http1 COMMAND neura_server_decoder_fuzz run http1 --seed 1 --iterations 50000)
        set_tests_properties(server-decoder-fuzz-worker-wire server-decoder-fuzz-worker-messages server-decoder-fuzz-http1
            PROPERTIES TIMEOUT 120)

        # Seeded mutation fuzzing of the host's answers to a worker's calls
        # (configuration, metrics and, with SQL, every SQL operation on an
        # SQLite pool), with the bytes held at once and the time per call
        # sequence bounded.
        add_executable(neura_worker_call_fuzz tests/fuzz/worker_call_fuzz.cpp)
        target_link_libraries(neura_worker_call_fuzz PRIVATE neura_server_worker neura_nvm Threads::Threads)
        if(TARGET neura_sql)
            target_link_libraries(neura_worker_call_fuzz PRIVATE neura_sql neura_sqlite3)
        endif()
        target_include_directories(neura_worker_call_fuzz PRIVATE src)
        neura_target_defaults(neura_worker_call_fuzz)
        add_test(NAME server-worker-call-fuzz COMMAND neura_worker_call_fuzz run --seed 1 --iterations 20000 --large-values)
        set_tests_properties(server-worker-call-fuzz PROPERTIES TIMEOUT 300)
    endif()

    add_executable(neura_http_wire_tests
        src/server/http_wire.cpp
        tests/server/http_wire_tests.cpp)
    target_include_directories(neura_http_wire_tests PRIVATE src)
    neura_target_defaults(neura_http_wire_tests)
    add_test(NAME server-http-wire COMMAND neura_http_wire_tests)

    # The server libraries' tests, wherever their targets are defined (on
    # Windows by cmake/windows/server.cmake).
    if(TARGET neura_server_http)
        find_package(Threads REQUIRED)
        add_executable(neura_http_connection_tests tests/server/http_connection_tests.cpp)
        target_link_libraries(neura_http_connection_tests PRIVATE neura_server_http Threads::Threads)
        neura_target_defaults(neura_http_connection_tests)
        add_test(NAME server-http-connection COMMAND neura_http_connection_tests)
        set_tests_properties(server-http-connection PROPERTIES TIMEOUT 60)

        if(NEURA_ENABLE_SERVER_TLS)
            add_executable(neura_http_tls_tests tests/server/http_tls_tests.cpp)
            target_link_libraries(neura_http_tls_tests PRIVATE neura_server_tls neura_openssl Threads::Threads)
            neura_target_defaults(neura_http_tls_tests)
            add_test(NAME server-http-tls COMMAND neura_http_tls_tests)
            set_tests_properties(server-http-tls PROPERTIES TIMEOUT 15)
        endif()

        if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
            add_executable(neura_http_reactor_tests tests/server/http_reactor_tests.cpp)
            target_link_libraries(neura_http_reactor_tests PRIVATE neura_server_listeners neura_server_http neura_platform Threads::Threads)
            neura_target_defaults(neura_http_reactor_tests)
            add_test(NAME server-http-reactor COMMAND neura_http_reactor_tests)
            set_tests_properties(server-http-reactor PROPERTIES TIMEOUT 120)
        endif()

        add_executable(neura_http_listener_foreground tests/server/http_listener_foreground.cpp)
        target_link_libraries(neura_http_listener_foreground PRIVATE neura_server_listeners Threads::Threads)
        neura_target_defaults(neura_http_listener_foreground)

        if(NEURA_ENABLE_SERVER_HTTP2)
            # The scripted HTTP/2 client of the server host tests.
            add_executable(neura_http2_test_client tests/server/http2_test_client.cpp)
            target_link_libraries(neura_http2_test_client PRIVATE neura_nghttp2)
            neura_target_defaults(neura_http2_test_client)
        endif()
    endif()

    add_executable(neura_project_toml_tests tests/project/toml_tests.cpp)
    target_link_libraries(neura_project_toml_tests PRIVATE neura_project)
    neura_target_defaults(neura_project_toml_tests)
    add_test(NAME project-toml COMMAND neura_project_toml_tests "${CMAKE_CURRENT_SOURCE_DIR}/tests/project")

    add_executable(neura_project_manifest_tests tests/project/manifest_tests.cpp)
    target_link_libraries(neura_project_manifest_tests PRIVATE neura_project)
    neura_target_defaults(neura_project_manifest_tests)
    add_test(NAME project-manifest
        COMMAND neura_project_manifest_tests "${CMAKE_CURRENT_SOURCE_DIR}/docs/design/Projects030.md")

    add_executable(neura_project_lock_tests tests/project/lock_tests.cpp)
    target_link_libraries(neura_project_lock_tests PRIVATE neura_project)
    neura_target_defaults(neura_project_lock_tests)
    add_test(NAME project-lock
        COMMAND neura_project_lock_tests "${CMAKE_CURRENT_SOURCE_DIR}/docs/design/Projects030.md")

    add_executable(neura_project_resolve_tests tests/project/resolve_tests.cpp)
    target_link_libraries(neura_project_resolve_tests PRIVATE neura_project)
    neura_target_defaults(neura_project_resolve_tests)
    add_test(NAME project-resolve COMMAND neura_project_resolve_tests)

    add_executable(neura_project_bundle_tests tests/project/bundle_tests.cpp)
    target_link_libraries(neura_project_bundle_tests PRIVATE neura_project)
    neura_target_defaults(neura_project_bundle_tests)
    add_test(NAME project-bundle COMMAND neura_project_bundle_tests)
    if(NOT WIN32)
        add_executable(neura_project_spawn_tests tests/project/spawn_tests.cpp)
        target_link_libraries(neura_project_spawn_tests PRIVATE neura_app neura_cli_core)
        neura_target_defaults(neura_project_spawn_tests)
        add_test(NAME project-spawn COMMAND neura_project_spawn_tests)
    endif()

    # Project builds end to end: every target kind, two paths compared, the refusals of
    # docs/design/Projects030.md and `neura run` of a bundle (tests/project/build.py).
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    # Compile-time evaluation (docs/lang/Comptime.md): check.py through the
    # public tools, and differential.py comparing compile-time results and
    # trap messages with the built image's.
    add_test(NAME comptime COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/comptime/check.py"
             "$<TARGET_FILE:neura>")
    add_test(NAME comptime-differential COMMAND "${Python3_EXECUTABLE}"
             "${CMAKE_CURRENT_SOURCE_DIR}/tests/comptime/differential.py" "$<TARGET_FILE:neura>")
    # Compile-time evaluation with module interfaces and finite tables.
    add_test(NAME comptime-modules COMMAND "${Python3_EXECUTABLE}"
             "${CMAKE_CURRENT_SOURCE_DIR}/tests/comptime/modules.py" "$<TARGET_FILE:neura>")
    set_tests_properties(comptime comptime-differential comptime-modules PROPERTIES TIMEOUT 600)
    add_test(NAME project-build COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/project/build.py"
        "$<TARGET_FILE:neura>" "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/project-build-tests")
    set_tests_properties(project-build PROPERTIES TIMEOUT 900)
    # `neura new` and its templates (tests/project/new.py).
    add_test(NAME project-new COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/project/new.py"
        "$<TARGET_FILE:neura>" "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/project-new-tests")
    set_tests_properties(project-new PROPERTIES TIMEOUT 900)
    # `neura dev` (tests/project/dev.py): reloads, stylesheet swaps, restarts and process-tree checks.
    # Registered only where neura-dev is built (see the neura-dev tool above).
    if(NOT WIN32 OR NEURA_WINDOWS_DEV)
        add_test(NAME project-dev COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/project/dev.py"
            "$<TARGET_FILE:neura>" "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/project-dev-tests")
        set_tests_properties(project-dev PROPERTIES TIMEOUT 600)
    endif()
    # `neura package` (tests/project/package.py); the desktop package only with the pinned engine.
    add_test(NAME project-package COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/project/package.py"
        "$<TARGET_FILE:neura>" "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/project-package-tests")
    set_tests_properties(project-package PROPERTIES TIMEOUT 900)
    if(NEURA_DESKTOP_ENGINE)
        set_tests_properties(project-package PROPERTIES ENVIRONMENT "NEURA_DESKTOP_ENGINE=${NEURA_DESKTOP_ENGINE}")
    endif()

    if(TARGET neura_launcher AND NOT WIN32)
        add_executable(neura_native_container_tests tests/native/container_cases.cpp)
        neura_target_defaults(neura_native_container_tests)
        # The launcher's host-memory exits (statuses 70 and 71, native-run): the
        # server host test's operator new preload (tests/server/host_fault_preload.cpp)
        # fails an allocation of one size on the main thread. The shipped launchers
        # link libstdc++ statically, so the preload cannot reach their operator new;
        # neura_launcher_fault is the same program linked to the shared libstdc++,
        # which neura build --native --launcher can embed. Linux only and never in
        # a sanitizer build, as the server host's test (below).
        set(NEURA_NATIVE_FAULT_OPTIONS)
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT CMAKE_CXX_FLAGS MATCHES "-fsanitize=")
            if(NOT TARGET neura_host_fault_preload)
                add_library(neura_host_fault_preload MODULE tests/server/host_fault_preload.cpp)
            endif()
            add_executable(neura_launcher_fault src/launcher/main.cpp)
            target_compile_definitions(neura_launcher_fault PRIVATE
                NEURA_LAUNCHER_TRIPLE="${neura_launcher_triple}" NEURA_LAUNCHER_FLAVOR=0)
            target_include_directories(neura_launcher_fault PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
            target_link_libraries(neura_launcher_fault PRIVATE neura_runner neura_nvm "${NEURA_STATIC_LIBFFI}")
            neura_target_defaults(neura_launcher_fault)
            add_dependencies(neura_native_container_tests neura_launcher_fault neura_host_fault_preload)
            list(APPEND NEURA_NATIVE_FAULT_OPTIONS "-DFAULT_LAUNCHER=$<TARGET_FILE:neura_launcher_fault>"
                "-DFAULT_PRELOAD=$<TARGET_FILE:neura_host_fault_preload>")
        endif()
        foreach(suite IN ITEMS build run container)
            add_test(NAME native-${suite} COMMAND ${CMAKE_COMMAND}
                "-DNEURA=$<TARGET_FILE:neura>"
                "-DLAUNCHER=$<TARGET_FILE:neura_launcher>"
                ${NEURA_NATIVE_FAULT_OPTIONS}
                "-DCONTAINER_TESTS=$<TARGET_FILE:neura_native_container_tests>"
                "-DSTRIP=${CMAKE_STRIP}"
                "-DSUITE=${suite}"
                "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
                "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/native-executable-${suite}"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/native/executable.cmake")
        endforeach()
    endif()

    add_test(NAME frontend COMMAND ${CMAKE_COMMAND}
        "-DNEURA=$<TARGET_FILE:neura>"
        "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
        "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/frontend-tests"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/frontend.cmake"
    )

    add_test(NAME module-contracts COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/modules/contracts.py" "$<TARGET_FILE:neura>")
    set_tests_properties(module-contracts PROPERTIES TIMEOUT 300)
    add_test(NAME module-parameters COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/modules/parameters.py" "$<TARGET_FILE:neura>")
    set_tests_properties(module-parameters PROPERTIES TIMEOUT 300)
    # The signing fixture and verification helper invoke the host CLI by name.
    find_program(NEURA_TEST_OPENSSL NAMES openssl PATHS ENV PATH NO_DEFAULT_PATH)
    if(NEURA_TEST_OPENSSL)
        add_test(NAME module-signatures COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/modules/signatures.py" "$<TARGET_FILE:neura>")
        set_tests_properties(module-signatures PROPERTIES TIMEOUT 300)
    endif()

    add_test(NAME parser-if-initializers COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/expressions/if_initializers.py" "$<TARGET_FILE:neura>")
    # Each import statement builds the image of the expression form it
    # replaces (docs/lang/Modules.md, Imports).
    add_test(NAME parser-import-statements COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/imports/statement-images.py" "$<TARGET_FILE:neura>")
    # An artifact before NeuraIR 1.21, written by an older compiler, reads
    # its class types as optionals (docs/NirFormat.md, Revision 1.21).
    add_test(NAME imports-legacy-classes COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/imports/legacy-classes.py" "$<TARGET_FILE:neura>")
    set_tests_properties(imports-legacy-classes PROPERTIES TIMEOUT 300)

    # Scoped tasks (docs/lang/Concurrency.md): conformance of the forms and
    # their checks, then compiled programs through every build route.
    add_test(NAME concurrency-frontend COMMAND ${CMAKE_COMMAND}
        "-DNEURA=$<TARGET_FILE:neura>"
        "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
        "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/concurrency-frontend-tests"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/frontend.cmake"
    )
    add_test(NAME concurrency-parallel-scheduler COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/parallel-scheduler.py" "$<TARGET_FILE:neura>")
    set_tests_properties(concurrency-parallel-scheduler PROPERTIES TIMEOUT 180)
    add_test(NAME concurrency-exit-order COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/exit-order.py" "$<TARGET_FILE:neura>")
    set_tests_properties(concurrency-exit-order PROPERTIES TIMEOUT 180)
    add_test(NAME concurrency-programs COMMAND ${CMAKE_COMMAND}
        "-DNEURA=$<TARGET_FILE:neura>"
        "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
        "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/concurrency-programs-tests"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/programs.cmake"
    )
    # Overlapping host I/O on the loopback interface and the real clock, with
    # concurrent record and replay (Concurrency.md sections 10.4 and 11).
    add_test(NAME concurrency-io COMMAND ${CMAKE_COMMAND}
        "-DNEURA=$<TARGET_FILE:neura>"
        "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
        "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/concurrency-io-tests"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/io.cmake"
    )

    # Virtual time, schedule exploration, and saved schedules (Concurrency.md section 14.4).
    add_test(NAME concurrency-schedules COMMAND ${CMAKE_COMMAND}
        "-DNEURA=$<TARGET_FILE:neura>"
        "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
        "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/concurrency-schedules-tests"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/schedules.cmake"
    )
    add_test(NAME nvm-parallel-task-lifecycle-model COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/model/test_parallel_task_lifecycle.py")
    set_tests_properties(nvm-parallel-task-lifecycle-model PROPERTIES TIMEOUT 15)
    add_test(NAME nvm-parallel-heap-gate-model COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/model/test_parallel_heap_gate.py")
    set_tests_properties(nvm-parallel-heap-gate-model PROPERTIES TIMEOUT 15)
    add_test(NAME nvm-reference-pair-reservation-model COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/model/test_reference_pair_reservation.py")
    set_tests_properties(nvm-reference-pair-reservation-model PROPERTIES TIMEOUT 15)
    add_test(NAME nvm-parallel-replay-model COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/model/parallel_replay.py")
    set_tests_properties(nvm-parallel-replay-model PROPERTIES TIMEOUT 30)
    add_test(NAME nvm-w1-benchmark-accounting COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/bench-service/test_w1.py")
    add_test(NAME nvm-w1-benchmark-eligibility COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/bench-service/test_matrix.py")
    set_tests_properties(nvm-w1-benchmark-accounting nvm-w1-benchmark-eligibility PROPERTIES TIMEOUT 15)
    add_test(NAME nvm-w2-response-contract COMMAND "${Python3_EXECUTABLE}" -B -m unittest discover
        -s "${CMAKE_CURRENT_SOURCE_DIR}/tests/bench-service" -p test_record_contract.py)
    set_tests_properties(nvm-w2-response-contract PROPERTIES TIMEOUT 15)
    add_test(NAME nvm-w3-response-contract COMMAND "${Python3_EXECUTABLE}" -B -m unittest discover
        -s "${CMAKE_CURRENT_SOURCE_DIR}/tests/bench-service" -p test_fanout_contract.py)
    set_tests_properties(nvm-w3-response-contract PROPERTIES TIMEOUT 15)
    add_test(NAME nvm-w2-w3-dependency-preflight COMMAND "${Python3_EXECUTABLE}" -B -m unittest discover
        -s "${CMAKE_CURRENT_SOURCE_DIR}/tests/bench-service" -p test_dependency_preflight.py)
    set_tests_properties(nvm-w2-w3-dependency-preflight PROPERTIES TIMEOUT 15)
    add_test(NAME nvm-w4-response-contract COMMAND "${Python3_EXECUTABLE}" -B -m unittest discover
        -s "${CMAKE_CURRENT_SOURCE_DIR}/tests/bench-service" -p test_digest_contract.py)
    set_tests_properties(nvm-w4-response-contract PROPERTIES TIMEOUT 15)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_test(NAME nvm-reference-stage-contract COMMAND "${Python3_EXECUTABLE}" -B -m unittest discover
            -s "${CMAKE_CURRENT_SOURCE_DIR}/tests/bench-service" -p test_reference_stage.py)
        set_tests_properties(nvm-reference-stage-contract PROPERTIES TIMEOUT 15)
        add_test(NAME nvm-w5-idle-contract COMMAND "${Python3_EXECUTABLE}" -B -m unittest discover
            -s "${CMAKE_CURRENT_SOURCE_DIR}/tests/bench-service" -p test_idle_epoch.py)
        add_test(NAME nvm-w6-overload-contract COMMAND "${Python3_EXECUTABLE}" -B -m unittest discover
            -s "${CMAKE_CURRENT_SOURCE_DIR}/tests/bench-service" -p test_overload.py)
        add_test(NAME nvm-w6-overload-driver COMMAND "${Python3_EXECUTABLE}" -B -m unittest discover
            -s "${CMAKE_CURRENT_SOURCE_DIR}/tests/bench-service" -p test_overload_driver.py)
        add_test(NAME nvm-w7-write-contract COMMAND "${Python3_EXECUTABLE}" -B -m unittest discover
            -s "${CMAKE_CURRENT_SOURCE_DIR}/tests/bench-service" -p test_write_contract.py)
        add_test(NAME nvm-w8-auth-contract COMMAND "${Python3_EXECUTABLE}" -B -m unittest discover
            -s "${CMAKE_CURRENT_SOURCE_DIR}/tests/bench-service" -p test_auth_contract.py)
        add_test(NAME nvm-w9-stream-contract COMMAND "${Python3_EXECUTABLE}" -B -m unittest discover
            -s "${CMAKE_CURRENT_SOURCE_DIR}/tests/bench-service" -p test_stream_contract.py)
        add_test(NAME nvm-w10-soak-contract COMMAND "${Python3_EXECUTABLE}" -B -m unittest discover
            -s "${CMAKE_CURRENT_SOURCE_DIR}/tests/bench-service" -p test_soak.py)
        add_test(NAME nvm-w10-soak-driver COMMAND "${Python3_EXECUTABLE}" -B -m unittest discover
            -s "${CMAKE_CURRENT_SOURCE_DIR}/tests/bench-service" -p test_soak_driver.py)
        add_test(NAME nvm-prepared-benchmark-compatibility COMMAND "${Python3_EXECUTABLE}" -B -m unittest discover
            -s "${CMAKE_CURRENT_SOURCE_DIR}/tests/bench-service" -p test_prepared_compatibility.py)
        set_tests_properties(nvm-prepared-benchmark-compatibility PROPERTIES TIMEOUT 15)
        add_test(NAME nvm-linux-release-evidence COMMAND "${Python3_EXECUTABLE}" -B -m unittest discover
            -s "${CMAKE_CURRENT_SOURCE_DIR}/tests/bench-service" -p test_release_evidence.py)
        set_tests_properties(nvm-linux-release-evidence PROPERTIES TIMEOUT 15)
        add_test(NAME nvm-prepared-lifecycle-evidence COMMAND "${Python3_EXECUTABLE}" -B -m unittest discover
            -s "${CMAKE_CURRENT_SOURCE_DIR}/tests/bench-service" -p test_prepared_lifecycle.py)
        set_tests_properties(nvm-prepared-lifecycle-evidence PROPERTIES TIMEOUT 15)
        set_tests_properties(nvm-w5-idle-contract nvm-w6-overload-contract nvm-w6-overload-driver nvm-w7-write-contract
            nvm-w8-auth-contract nvm-w9-stream-contract nvm-w10-soak-contract nvm-w10-soak-driver PROPERTIES TIMEOUT 15)

        # The native v2 compatibility fixture uses Linux library names.
        add_test(NAME concurrency-legacy-traces COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/replay/legacy.py"
            --neura "${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            --runner "$<TARGET_FILE:neura-run>")
        set_tests_properties(concurrency-legacy-traces PROPERTIES TIMEOUT 600 FIXTURES_REQUIRED stdlib)

        add_executable(neura_parallel_trace_reference_tests src/nvm/parallel_trace.cpp
            src/nvm/parallel_trace_reference.cpp tests/backend/parallel_trace_reference_tests.cpp
            tests/backend/parallel_trace_qualification.cpp)
        target_link_libraries(neura_parallel_trace_reference_tests PRIVATE neura_nvm neura_hash)
        target_include_directories(neura_parallel_trace_reference_tests PRIVATE src)
        neura_target_defaults(neura_parallel_trace_reference_tests)
        add_test(NAME nvm-internal-reference-replay COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DREPLAY_TEST=$<TARGET_FILE:neura_parallel_trace_reference_tests>"
            "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
            "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/reference-clock-replay"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/replay/reference-profile.cmake")
        set_tests_properties(nvm-internal-reference-replay PROPERTIES TIMEOUT 150 FIXTURES_REQUIRED stdlib)

        add_test(NAME nvm-bounded-replay-qualification COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DREPLAY_TEST=$<TARGET_FILE:neura_parallel_trace_reference_tests>"
            "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/replay/reference-sleep.nra"
            "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/bounded-replay-qualification"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/replay/bounded-qualification.cmake")
        set_tests_properties(nvm-bounded-replay-qualification PROPERTIES TIMEOUT 90 FIXTURES_REQUIRED stdlib)

        add_test(NAME nvm-reference-root-audit COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/vm-root-audit.py"
            "${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}")
        set_tests_properties(nvm-reference-root-audit PROPERTIES TIMEOUT 180 FIXTURES_REQUIRED stdlib)

        if(UNIX)
            add_executable(neura_h1_host_join_tests tests/concurrency/h1-host-join/check.cpp)
            target_include_directories(neura_h1_host_join_tests PRIVATE src)
            target_link_libraries(neura_h1_host_join_tests PRIVATE neura_nvm Threads::Threads)
            neura_target_defaults(neura_h1_host_join_tests)
            add_test(NAME nvm-h1-host-join-roots COMMAND "${Python3_EXECUTABLE}" -B
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/h1-host-join/check.py"
                "${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
                "${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neurac${CMAKE_EXECUTABLE_SUFFIX}"
                "${CMAKE_CURRENT_SOURCE_DIR}/stdlib"
                "$<TARGET_FILE:neura_h1_host_join_tests>")
            set_tests_properties(nvm-h1-host-join-roots PROPERTIES TIMEOUT 90 FIXTURES_REQUIRED stdlib)

            add_executable(neura_resident_host_wait_tests src/nvm/parallel_trace.cpp tests/concurrency/resident-host-wait/check.cpp)
            target_include_directories(neura_resident_host_wait_tests PRIVATE src)
            target_link_libraries(neura_resident_host_wait_tests PRIVATE neura_nvm neura_hash Threads::Threads)
            neura_target_defaults(neura_resident_host_wait_tests)
            add_test(NAME nvm-resident-host-wait COMMAND "${Python3_EXECUTABLE}" -B
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/resident-host-wait/check.py"
                "${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
                "${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neurac${CMAKE_EXECUTABLE_SUFFIX}"
                "${CMAKE_CURRENT_SOURCE_DIR}/stdlib"
                "$<TARGET_FILE:neura_resident_host_wait_tests>")
            set_tests_properties(nvm-resident-host-wait PROPERTIES TIMEOUT 120 FIXTURES_REQUIRED stdlib
                LABELS nvm-scheduler-diagnostics)
        endif()
    endif()

    # Compare execution tiers at each quantum, including recorded scheduler
    # inputs and choices. Keep the fixture groups independently bounded.
    # These two programs take almost half the time of theirs, so each is an
    # entry of its own. The others are divided: part i of n runs every n-th
    # of them from the i-th one on, so a new program falls into a part.
    set(neura_tier_program_parts 3)
    set(tier_programs_arguments)
    set(tier_programs_entries)
    foreach(program IN ITEMS detached tasks-helpers)
        add_test(NAME concurrency-tiers-programs-${program} COMMAND ${CMAKE_COMMAND}
            "-DNEURA=$<TARGET_FILE:neura>"
            "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
            "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/concurrency-tiers-programs-${program}-tests"
            -DSECTION=programs "-DONLY=${program}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/tiers.cmake")
        set_tests_properties(concurrency-tiers-programs-${program} PROPERTIES TIMEOUT 600)
        list(APPEND tier_programs_arguments "-DWITHOUT_${program}=ON")
        list(APPEND tier_programs_entries "-DONLY=${program}")
    endforeach()
    foreach(part RANGE 1 ${neura_tier_program_parts})
        add_test(NAME concurrency-tiers-programs-${part} COMMAND ${CMAKE_COMMAND}
            "-DNEURA=$<TARGET_FILE:neura>"
            "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
            "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/concurrency-tiers-programs-${part}-tests"
            -DSECTION=programs "-DPART=${part}/${neura_tier_program_parts}" ${tier_programs_arguments}
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/tiers.cmake")
        set_tests_properties(concurrency-tiers-programs-${part} PROPERTIES TIMEOUT 600)
        string(JOIN " " arguments "-DPART=${part}/${neura_tier_program_parts}" ${tier_programs_arguments})
        list(APPEND tier_programs_entries "${arguments}")
    endforeach()
    # The entries above hold each program of the section once.
    add_test(NAME concurrency-tiers-programs-parts COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/tier-parts.py" "${CMAKE_COMMAND}"
        "${CMAKE_CURRENT_SOURCE_DIR}" programs ${tier_programs_entries})
    foreach(section IN ITEMS monitors io parallel special schedules)
        add_test(NAME concurrency-tiers-${section} COMMAND ${CMAKE_COMMAND}
            "-DNEURA=$<TARGET_FILE:neura>"
            "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
            "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/concurrency-tiers-${section}-tests"
            "-DSECTION=${section}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/tiers.cmake")
        set_tests_properties(concurrency-tiers-${section} PROPERTIES TIMEOUT 600)
    endforeach()
    # Only x86-64 Linux emits Tier 3 machine code. This independent probe
    # fails when the runs above had no native task entries to compare.
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND neura_host_arch STREQUAL "x86_64")
        add_test(NAME concurrency-tiers-nonvacuity COMMAND ${CMAKE_COMMAND}
            "-DNEURA=$<TARGET_FILE:neura>"
            "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
            "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/concurrency-tiers-nonvacuity-tests"
            -DSECTION=nonvacuity
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/tiers.cmake")
        set_tests_properties(concurrency-tiers-nonvacuity PROPERTIES TIMEOUT 120)
    endif()

    # Monitors: #Synchronized methods on shared instances (Concurrency.md section 8.1).
    add_test(NAME concurrency-monitors COMMAND ${CMAKE_COMMAND}
        "-DNEURA=$<TARGET_FILE:neura>"
        "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
        "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/concurrency-monitors-tests"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/monitors.cmake"
    )

    add_test(NAME concurrency-collector COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/collector/check.py" "$<TARGET_FILE:neura>")
    add_test(NAME concurrency-parallel-globals COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/parallel-globals.py" "$<TARGET_FILE:neura>")
    add_test(NAME concurrency-parallel COMMAND ${CMAKE_COMMAND}
        "-DNEURA=$<TARGET_FILE:neura>"
        "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
        "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/concurrency-parallel-tests"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/parallel.cmake"
    )

    add_test(NAME parser-dot-tags COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/tags/dot_tags.py" "$<TARGET_FILE:neura>")
    add_test(NAME tags-step-limits COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/parameters/equivalence.py" "$<TARGET_FILE:neura>"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/tags/steps" --every-mode)

    add_test(NAME source-docs COMMAND "${CMAKE_COMMAND}"
        "-DNEURA=$<TARGET_FILE:neura>"
        "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/source-docs-tests"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/source-docs.cmake"
    )
    # Editor protocol contracts execute real compiler and runtime paths.
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    if(TARGET neura_http_listener_foreground)
        set(NEURA_SERVER_LISTENER_TEST_OPTIONS)
        if(NEURA_ENABLE_SERVER_TLS)
            list(APPEND NEURA_SERVER_LISTENER_TEST_OPTIONS --openssl "${NEURA_SERVER_TEST_OPENSSL}")
        endif()
        add_test(NAME server-http-listeners COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/http_listener_foreground.py"
            "$<TARGET_FILE:neura_http_listener_foreground>" ${NEURA_SERVER_LISTENER_TEST_OPTIONS})
        set_tests_properties(server-http-listeners PROPERTIES TIMEOUT 20)
    endif()
    if(TARGET neura-server-host)
        # A Neura server image under the server host: HTTP, HTTPS when the
        # build has TLS, malformed and oversized input, limits, traps,
        # record and replay, the drain, and 1,000 requests of load.
        set(NEURA_SERVER_HOST_TEST_OPTIONS)
        if(NEURA_ENABLE_SERVER_TLS)
            list(APPEND NEURA_SERVER_HOST_TEST_OPTIONS --tls --openssl "${NEURA_SERVER_TEST_OPENSSL}")
        endif()
        # The curl of the HTTPS and HTTP/2 cases. A build with HTTP/2 wants a curl
        # that has it (`curl --version` lists HTTP2 among its Features): the first
        # curl on a PATH may not (Windows' own curl.exe is Schannel without
        # nghttp2). Every curl on the PATH is tried in order, then (Windows) the
        # curls of MSYS2 and Git for Windows; the first with HTTP2 is used.
        # -DNEURA_SERVER_TEST_CURL=<path> names the only candidate. When no
        # candidate has HTTP2, a build on Windows uses the first curl that runs
        # and passes --curl-no-http2, so the test skips exactly the checks that
        # need curl's HTTP/2 (docs/ContinuousIntegration.md); elsewhere the curl
        # cases are skipped altogether, and Tier 1's Linux job requires a curl
        # with HTTP/2. NEURA_SERVER_TEST_CURL_HTTP2 records which it is.
        set(NEURA_SERVER_TEST_CURL "" CACHE FILEPATH "curl for the server host test (empty: search the PATH)")
        set(neura_curl_candidates)
        if(NEURA_SERVER_TEST_CURL)
            list(APPEND neura_curl_candidates "${NEURA_SERVER_TEST_CURL}")
        else()
            file(TO_CMAKE_PATH "$ENV{PATH}" neura_curl_path)
            foreach(directory IN LISTS neura_curl_path)
                list(APPEND neura_curl_candidates "${directory}/curl" "${directory}/curl.exe")
            endforeach()
            if(WIN32)
                file(TO_CMAKE_PATH "$ENV{ProgramFiles}" neura_program_files)
                foreach(directory IN ITEMS C:/msys64/usr/bin C:/msys64/mingw64/bin C:/msys64/ucrt64/bin
                        "${neura_program_files}/Git/ucrt64/bin" "${neura_program_files}/Git/mingw64/bin"
                        "${neura_program_files}/Git/usr/bin")
                    list(APPEND neura_curl_candidates "${directory}/curl.exe")
                endforeach()
            endif()
        endif()
        set(neura_server_test_curl)
        set(neura_server_test_curl_http2 OFF)
        set(neura_first_working_curl)
        foreach(candidate IN LISTS neura_curl_candidates)
            if(NOT EXISTS "${candidate}" OR IS_DIRECTORY "${candidate}")
                continue()
            endif()
            execute_process(COMMAND "${candidate}" --version RESULT_VARIABLE neura_curl_status
                OUTPUT_VARIABLE neura_curl_version ERROR_QUIET)
            if(NOT neura_curl_status EQUAL 0)
                continue()
            endif()
            if(NOT neura_first_working_curl)
                set(neura_first_working_curl "${candidate}")
            endif()
            if(neura_curl_version MATCHES "Features:[^\n]* HTTP2")
                set(neura_server_test_curl "${candidate}")
                set(neura_server_test_curl_http2 ON)
                break()
            endif()
        endforeach()
        if(NOT neura_server_test_curl AND neura_first_working_curl AND (WIN32 OR NOT NEURA_ENABLE_SERVER_HTTP2))
            set(neura_server_test_curl "${neura_first_working_curl}")
        endif()
        # The curl in use and whether it has HTTP/2, for the CI steps that report or require them.
        set(NEURA_SERVER_TEST_CURL_USED "${neura_server_test_curl}" CACHE INTERNAL "The curl the server host test uses" FORCE)
        set(NEURA_SERVER_TEST_CURL_HTTP2 "${neura_server_test_curl_http2}" CACHE INTERNAL "That curl has HTTP/2" FORCE)
        if(neura_server_test_curl)
            message(STATUS "Server host test curl: ${neura_server_test_curl} (HTTP/2: ${neura_server_test_curl_http2})")
            list(APPEND NEURA_SERVER_HOST_TEST_OPTIONS --curl "${neura_server_test_curl}")
            if(NEURA_ENABLE_SERVER_HTTP2 AND NOT neura_server_test_curl_http2)
                list(APPEND NEURA_SERVER_HOST_TEST_OPTIONS --curl-no-http2)
            endif()
        else()
            message(STATUS "Server host test curl: none usable, so the curl cases are skipped "
                "(a build with HTTP/2 needs a curl whose Features list HTTP2)")
        endif()
        # A host-memory failure in the host's main thread (test_host_memory_failure).
        # The preload replaces operator new for the whole process, and a sanitizer
        # runtime (address, thread, undefined) replaces or wraps it too, changing
        # the allocation and abort behaviour the test checks. So it is built only
        # on Linux and only without any -fsanitize flag; the test skips without it.
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT CMAKE_CXX_FLAGS MATCHES "-fsanitize=")
            if(NOT TARGET neura_host_fault_preload)
                add_library(neura_host_fault_preload MODULE tests/server/host_fault_preload.cpp)
            endif()
            list(APPEND NEURA_SERVER_HOST_TEST_OPTIONS --fault-preload "$<TARGET_FILE:neura_host_fault_preload>")
        endif()
        if(TARGET neura_http2_test_client)
            list(APPEND NEURA_SERVER_HOST_TEST_OPTIONS --http2-client "$<TARGET_FILE:neura_http2_test_client>")
        endif()
        add_test(NAME server-host COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/server_host_test.py"
            --neura "$<TARGET_FILE:neura>" --host "$<TARGET_FILE:neura-server-host>"
            --source "${CMAKE_CURRENT_SOURCE_DIR}" --work "${CMAKE_CURRENT_BINARY_DIR}/server-host-test"
            ${NEURA_SERVER_HOST_TEST_OPTIONS})
        set_tests_properties(server-host PROPERTIES TIMEOUT 300)
        # The wire, limit, deadline and drain tests again, served in process
        # from one event loop and from three.
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
            foreach(executors 1 3)
                add_test(NAME server-host-executors-${executors} COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/server_host_test.py"
                    --neura "$<TARGET_FILE:neura>" --host "$<TARGET_FILE:neura-server-host>"
                    --source "${CMAKE_CURRENT_SOURCE_DIR}"
                    --work "${CMAKE_CURRENT_BINARY_DIR}/server-host-executors-${executors}-test"
                    "--host-options=--isolation=in-process --in-process-executors=${executors}"
                    --only "test_basic,test_limits,test_step_limit,test_streaming,test_streamed_request_body,test_http_body_adapters,test_deadline_from_head,test_keep_alive_latency,test_admin,test_drain_waiting,test_drain_completes_responses,test_startup_check,test_in_process_deadline,test_in_process_slots,test_slow_bodies,test_out_of_descriptors")
                set_tests_properties(server-host-executors-${executors} PROPERTIES TIMEOUT 300)
            endforeach()
            # Without HTTP/2 the option is left out; a generator expression
            # would leave an empty argument.
            set(in_process_fetch_options)
            if(NEURA_ENABLE_SERVER_HTTP2)
                list(APPEND in_process_fetch_options --http2)
            endif()
            add_test(NAME server-in-process-fetch COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/in_process_fetch.py"
                --neura "$<TARGET_FILE:neura>" --host "$<TARGET_FILE:neura-server-host>"
                --source "${CMAKE_CURRENT_SOURCE_DIR}" --work "${CMAKE_CURRENT_BINARY_DIR}/server-in-process-fetch-test"
                ${in_process_fetch_options})
            set_tests_properties(server-in-process-fetch PROPERTIES TIMEOUT 300)
        endif()

        if(TARGET neura_worker_mux_loop_tests)
            add_test(NAME server-mux-bodyless-app COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/mux_bodyless_app.py"
                --neura "${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
                --worker-fixture "$<TARGET_FILE:neura_worker_mux_loop_tests>"
                --server-host "$<TARGET_FILE:neura-server-host>"
                --source "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures/mux-bodyless-app.nra"
                --work "${CMAKE_CURRENT_BINARY_DIR}/server-mux-bodyless-app-test")
            set_tests_properties(server-mux-bodyless-app PROPERTIES TIMEOUT 90 FIXTURES_REQUIRED stdlib)
        endif()
        if(TARGET neura-private-credited-isolated)
            add_test(NAME server-private-credited-isolated COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/private_credited_isolated.py"
                --neura "${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
                --runner "$<TARGET_FILE:neura-private-credited-isolated>"
                --source "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures/credited-isolated-app.nra"
                --work "${CMAKE_CURRENT_BINARY_DIR}/server-private-credited-isolated-test")
            set_tests_properties(server-private-credited-isolated PROPERTIES TIMEOUT 65 SKIP_RETURN_CODE 77
                FIXTURES_REQUIRED stdlib LABELS nvm-scheduler-diagnostics)
            add_test(NAME server-private-credited-isolated-reset-drain COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/private_credited_isolated.py"
                --neura "${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
                --runner "$<TARGET_FILE:neura-private-credited-isolated>"
                --case reset-drain
                --source "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures/credited-isolated-app.nra"
                --work "${CMAKE_CURRENT_BINARY_DIR}/server-private-credited-isolated-reset-drain-test")
            set_tests_properties(server-private-credited-isolated-reset-drain PROPERTIES TIMEOUT 65 SKIP_RETURN_CODE 77
                FIXTURES_REQUIRED stdlib LABELS nvm-scheduler-diagnostics)
            add_test(NAME server-private-credited-isolated-hard-cutoff COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/private_credited_isolated.py"
                --neura "${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
                --runner "$<TARGET_FILE:neura-private-credited-isolated>"
                --case hard-cutoff
                --source "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures/credited-isolated-app.nra"
                --work "${CMAKE_CURRENT_BINARY_DIR}/server-private-credited-isolated-hard-cutoff-test")
            set_tests_properties(server-private-credited-isolated-hard-cutoff PROPERTIES TIMEOUT 65 SKIP_RETURN_CODE 77
                FIXTURES_REQUIRED stdlib LABELS nvm-scheduler-diagnostics)
            add_test(NAME server-private-credited-isolated-trusted-receipt COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/private_credited_isolated.py"
                --neura "${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
                --runner "$<TARGET_FILE:neura-private-credited-isolated>"
                --case receipt
                --source "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures/credited-receipt-app.nra"
                --deny-source "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures/prepared-config-boundary.nra"
                --work "${CMAKE_CURRENT_BINARY_DIR}/server-private-credited-isolated-trusted-receipt-test")
            set_tests_properties(server-private-credited-isolated-trusted-receipt PROPERTIES TIMEOUT 105 SKIP_RETURN_CODE 77
                FIXTURES_REQUIRED stdlib LABELS nvm-scheduler-diagnostics)
        endif()
        if(TARGET neura_initialized_app_seed_tests AND TARGET neurac)
            add_test(NAME server-initialized-app-seed COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/initialized_app_seed.py"
                --neura "$<TARGET_FILE:neura>" --neurac "$<TARGET_FILE:neurac>"
                --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/stdlib"
                --fixtures "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures"
                --fixture "$<TARGET_FILE:neura_initialized_app_seed_tests>"
                --work "${CMAKE_CURRENT_BINARY_DIR}/server-initialized-app-seed-test")
            set_tests_properties(server-initialized-app-seed PROPERTIES TIMEOUT 70)
        endif()
        if(TARGET neura_initialized_app_record_tests AND TARGET neurac)
            add_test(NAME server-initialized-app-record COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/initialized_app_record.py"
                --neura "$<TARGET_FILE:neura>" --neurac "$<TARGET_FILE:neurac>"
                --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/stdlib"
                --fixtures "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures"
                --fixture "$<TARGET_FILE:neura_initialized_app_record_tests>"
                --work "${CMAKE_CURRENT_BINARY_DIR}/server-initialized-app-record-test")
            set_tests_properties(server-initialized-app-record PROPERTIES TIMEOUT 140 LABELS nvm-scheduler-diagnostics)
            add_test(NAME server-initialized-app-owned-tree COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/initialized_app_record.py" --owned-tree
                --neura "$<TARGET_FILE:neura>" --neurac "$<TARGET_FILE:neurac>"
                --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/stdlib"
                --fixtures "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures"
                --fixture "$<TARGET_FILE:neura_initialized_app_record_tests>"
                --work "${CMAKE_CURRENT_BINARY_DIR}/server-initialized-app-owned-tree-test")
            set_tests_properties(server-initialized-app-owned-tree PROPERTIES TIMEOUT 140 LABELS nvm-scheduler-diagnostics)
        endif()
        if(TARGET neura_versioned_app_root_tests AND TARGET neurac)
            add_test(NAME server-versioned-app-root COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/versioned_app_root.py"
                --neura "$<TARGET_FILE:neura>" --neurac "$<TARGET_FILE:neurac>"
                --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/stdlib"
                --fixtures "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures"
                --fixture "$<TARGET_FILE:neura_versioned_app_root_tests>"
                --work "${CMAKE_CURRENT_BINARY_DIR}/server-versioned-app-root-test")
            set_tests_properties(server-versioned-app-root PROPERTIES TIMEOUT 80)
        endif()
        if(TARGET neura_scoped_heap_app_tests AND TARGET neurac)
            add_test(NAME server-scoped-heap-app COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/scoped_heap_app.py"
                --neura "$<TARGET_FILE:neura>" --neurac "$<TARGET_FILE:neurac>"
                --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/stdlib"
                --fixtures "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures"
                --fixture "$<TARGET_FILE:neura_scoped_heap_app_tests>"
                --work "${CMAKE_CURRENT_BINARY_DIR}/server-scoped-heap-app-test")
            set_tests_properties(server-scoped-heap-app PROPERTIES TIMEOUT 45)
        endif()
        if(TARGET neura_scoped_app_replay_tests AND TARGET neurac)
            add_test(NAME server-scoped-app-replay COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/scoped_heap_app.py"
                --neura "$<TARGET_FILE:neura>" --neurac "$<TARGET_FILE:neurac>"
                --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/stdlib"
                --fixtures "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures"
                --fixture "$<TARGET_FILE:neura_scoped_app_replay_tests>"
                --work "${CMAKE_CURRENT_BINARY_DIR}/server-scoped-app-replay-test")
            set_tests_properties(server-scoped-app-replay PROPERTIES TIMEOUT 45)
        endif()
        if(TARGET neura_dynamic_scoped_app_host AND TARGET neurac)
            add_test(NAME server-dynamic-scoped-app COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/scoped_heap_app.py" --dynamic
                --neura "$<TARGET_FILE:neura>" --neurac "$<TARGET_FILE:neurac>"
                --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/stdlib"
                --fixtures "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures"
                --fixture "$<TARGET_FILE:neura_dynamic_scoped_app_host>"
                --work "${CMAKE_CURRENT_BINARY_DIR}/server-dynamic-scoped-app-test")
            set_tests_properties(server-dynamic-scoped-app PROPERTIES TIMEOUT 45)
        endif()
        if(TARGET neura_prepared_scoped_app_host AND TARGET neurac)
            add_test(NAME server-prepared-scoped-app COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/scoped_heap_app.py"
                --prepared-host "$<TARGET_FILE:neura-server-host>"
                --neura "$<TARGET_FILE:neura>" --neurac "$<TARGET_FILE:neurac>"
                --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/stdlib"
                --fixtures "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures"
                --fixture "$<TARGET_FILE:neura_prepared_scoped_app_host>"
                --work "${CMAKE_CURRENT_BINARY_DIR}/server-prepared-scoped-app-test")
            set_tests_properties(server-prepared-scoped-app PROPERTIES TIMEOUT 60)
        endif()
        if(TARGET neura_prepared_scoped_stream AND TARGET neurac)
            add_test(NAME server-prepared-scoped-stream COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/scoped_heap_app.py" --confined-stream-v2
                --neura "$<TARGET_FILE:neura>" --neurac "$<TARGET_FILE:neurac>"
                --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/stdlib"
                --fixtures "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures"
                --fixture "$<TARGET_FILE:neura_prepared_scoped_stream>"
                --work "${CMAKE_CURRENT_BINARY_DIR}/server-prepared-scoped-stream-test")
            set_tests_properties(server-prepared-scoped-stream PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77)
            add_test(NAME server-prepared-scoped-duplex COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/scoped_heap_app.py" --scoped-duplex-v3
                --neura "$<TARGET_FILE:neura>" --neurac "$<TARGET_FILE:neurac>"
                --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/stdlib"
                --fixtures "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures"
                --fixture "$<TARGET_FILE:neura_prepared_scoped_stream>"
                --work "${CMAKE_CURRENT_BINARY_DIR}/server-prepared-scoped-duplex-test")
            set_tests_properties(server-prepared-scoped-duplex PROPERTIES TIMEOUT 65 SKIP_RETURN_CODE 77)
        endif()
        if(TARGET neura_scoped_lookup_profile_tests AND TARGET neurac)
            add_test(NAME server-private-scoped-lookup-sdk COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/scoped_heap_app.py" --private-lookup-preflight
                --neura "$<TARGET_FILE:neura>" --neurac "$<TARGET_FILE:neurac>"
                --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/stdlib"
                --fixtures "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures"
                --fixture "$<TARGET_FILE:neura_scoped_lookup_profile_tests>"
                --work "${CMAKE_CURRENT_BINARY_DIR}/server-private-scoped-lookup-sdk-test")
            set_tests_properties(server-private-scoped-lookup-sdk PROPERTIES TIMEOUT 150 LABELS nvm-scheduler-diagnostics)
            if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND TARGET neura_sqlite3)
                add_test(NAME server-private-scoped-lookup-bridge COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/scoped_heap_app.py" --private-lookup-wire-bridge
                    --neura "$<TARGET_FILE:neura>" --neurac "$<TARGET_FILE:neurac>"
                    --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/stdlib"
                    --fixtures "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures"
                    --fixture "$<TARGET_FILE:neura_scoped_lookup_profile_tests>"
                    --work "${CMAKE_CURRENT_BINARY_DIR}/server-private-scoped-lookup-bridge-test")
                set_tests_properties(server-private-scoped-lookup-bridge PROPERTIES TIMEOUT 150 LABELS nvm-scheduler-diagnostics)
                add_test(NAME server-private-scoped-lookup-reviewed-host-relay COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/scoped_heap_app.py" --private-lookup-reviewed-host-relay
                    --neura "$<TARGET_FILE:neura>" --neurac "$<TARGET_FILE:neurac>"
                    --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/stdlib"
                    --fixtures "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures"
                    --fixture "$<TARGET_FILE:neura_scoped_lookup_profile_tests>"
                    --work "${CMAKE_CURRENT_BINARY_DIR}/server-private-scoped-lookup-reviewed-host-relay-test")
                set_tests_properties(server-private-scoped-lookup-reviewed-host-relay PROPERTIES TIMEOUT 150 SKIP_RETURN_CODE 77 LABELS nvm-scheduler-diagnostics)
                add_test(NAME server-private-scoped-lookup-reviewed-http COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/scoped_heap_app.py" --private-lookup-reviewed-http
                    --neura "$<TARGET_FILE:neura>" --neurac "$<TARGET_FILE:neurac>"
                    --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/stdlib"
                    --fixtures "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures"
                    --fixture "$<TARGET_FILE:neura_scoped_lookup_profile_tests>"
                    --work "${CMAKE_CURRENT_BINARY_DIR}/server-private-scoped-lookup-reviewed-http-test")
                set_tests_properties(server-private-scoped-lookup-reviewed-http PROPERTIES TIMEOUT 150 SKIP_RETURN_CODE 77 LABELS nvm-scheduler-diagnostics)
                add_test(NAME server-private-scoped-lookup-reviewed-http-assigned-loss COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/scoped_heap_app.py" --private-lookup-reviewed-http-assigned-loss
                    --neura "$<TARGET_FILE:neura>" --neurac "$<TARGET_FILE:neurac>"
                    --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/stdlib"
                    --fixtures "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures"
                    --fixture "$<TARGET_FILE:neura_scoped_lookup_profile_tests>"
                    --work "${CMAKE_CURRENT_BINARY_DIR}/server-private-scoped-lookup-reviewed-http-assigned-loss-test")
                set_tests_properties(server-private-scoped-lookup-reviewed-http-assigned-loss PROPERTIES TIMEOUT 150 SKIP_RETURN_CODE 77 LABELS nvm-scheduler-diagnostics)
                add_test(NAME server-private-scoped-lookup-reviewed-http-ingress-abort COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/scoped_heap_app.py" --private-lookup-reviewed-http-ingress-abort
                    --neura "$<TARGET_FILE:neura>" --neurac "$<TARGET_FILE:neurac>"
                    --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/stdlib"
                    --fixtures "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures"
                    --fixture "$<TARGET_FILE:neura_scoped_lookup_profile_tests>"
                    --work "${CMAKE_CURRENT_BINARY_DIR}/server-private-scoped-lookup-reviewed-http-ingress-abort-test")
                set_tests_properties(server-private-scoped-lookup-reviewed-http-ingress-abort PROPERTIES TIMEOUT 150 SKIP_RETURN_CODE 77 LABELS nvm-scheduler-diagnostics)
                add_test(NAME server-private-scoped-lookup-reviewed-http-controlled-permit COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/scoped_heap_app.py" --private-lookup-reviewed-http-controlled-permit
                    --neura "$<TARGET_FILE:neura>" --neurac "$<TARGET_FILE:neurac>"
                    --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/stdlib"
                    --fixtures "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures"
                    --fixture "$<TARGET_FILE:neura_scoped_lookup_profile_tests>"
                    --work "${CMAKE_CURRENT_BINARY_DIR}/server-private-scoped-lookup-reviewed-http-controlled-permit-test")
                set_tests_properties(server-private-scoped-lookup-reviewed-http-controlled-permit PROPERTIES TIMEOUT 150 SKIP_RETURN_CODE 77 LABELS nvm-scheduler-diagnostics)
                add_test(NAME server-private-scoped-lookup-reviewed-http-capacity COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/scoped_heap_app.py" --private-lookup-reviewed-http-capacity
                    --neura "$<TARGET_FILE:neura>" --neurac "$<TARGET_FILE:neurac>"
                    --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/stdlib"
                    --fixtures "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures"
                    --fixture "$<TARGET_FILE:neura_scoped_lookup_profile_tests>"
                    --work "${CMAKE_CURRENT_BINARY_DIR}/server-private-scoped-lookup-reviewed-http-capacity-test")
                set_tests_properties(server-private-scoped-lookup-reviewed-http-capacity PROPERTIES TIMEOUT 150 SKIP_RETURN_CODE 77 LABELS nvm-scheduler-diagnostics)
                add_test(NAME server-private-scoped-lookup-reviewed-http-supervised-debt COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/scoped_heap_app.py" --private-lookup-reviewed-http-supervised-debt
                    --neura "$<TARGET_FILE:neura>" --neurac "$<TARGET_FILE:neurac>"
                    --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/stdlib"
                    --fixtures "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures"
                    --fixture "$<TARGET_FILE:neura_scoped_lookup_profile_tests>"
                    --work "${CMAKE_CURRENT_BINARY_DIR}/server-private-scoped-lookup-reviewed-http-supervised-debt-test")
                set_tests_properties(server-private-scoped-lookup-reviewed-http-supervised-debt PROPERTIES TIMEOUT 150 SKIP_RETURN_CODE 77 LABELS nvm-scheduler-diagnostics)
                add_test(NAME server-private-scoped-lookup-reviewed-http-host-governance COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/scoped_heap_app.py" --private-lookup-reviewed-http-host-governance
                    --neura "$<TARGET_FILE:neura>" --neurac "$<TARGET_FILE:neurac>"
                    --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/stdlib"
                    --fixtures "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures"
                    --fixture "$<TARGET_FILE:neura_scoped_lookup_profile_tests>"
                    --work "${CMAKE_CURRENT_BINARY_DIR}/server-private-scoped-lookup-reviewed-http-host-governance-test")
                set_tests_properties(server-private-scoped-lookup-reviewed-http-host-governance PROPERTIES TIMEOUT 150 SKIP_RETURN_CODE 77 LABELS nvm-scheduler-diagnostics)
                add_test(NAME server-private-scoped-lookup-reviewed-http-renewal COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/scoped_heap_app.py" --private-lookup-reviewed-http-renewal
                    --neura "$<TARGET_FILE:neura>" --neurac "$<TARGET_FILE:neurac>"
                    --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/stdlib"
                    --fixtures "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures"
                    --fixture "$<TARGET_FILE:neura_scoped_lookup_profile_tests>"
                    --work "${CMAKE_CURRENT_BINARY_DIR}/server-private-scoped-lookup-reviewed-http-renewal-test")
                set_tests_properties(server-private-scoped-lookup-reviewed-http-renewal PROPERTIES TIMEOUT 150 SKIP_RETURN_CODE 77 LABELS nvm-scheduler-diagnostics)
                add_test(NAME server-private-scoped-lookup-reviewed-http-wall COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/scoped_heap_app.py" --private-lookup-reviewed-http-wall
                    --neura "$<TARGET_FILE:neura>" --neurac "$<TARGET_FILE:neurac>"
                    --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/stdlib"
                    --fixtures "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures"
                    --fixture "$<TARGET_FILE:neura_scoped_lookup_profile_tests>"
                    --work "${CMAKE_CURRENT_BINARY_DIR}/server-private-scoped-lookup-reviewed-http-wall-test")
                set_tests_properties(server-private-scoped-lookup-reviewed-http-wall PROPERTIES TIMEOUT 150 SKIP_RETURN_CODE 77 LABELS nvm-scheduler-diagnostics)
                add_test(NAME server-private-scoped-lookup-reviewed-worker COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/scoped_heap_app.py" --private-lookup-reviewed-worker
                    --neura "$<TARGET_FILE:neura>" --neurac "$<TARGET_FILE:neurac>"
                    --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/stdlib"
                    --fixtures "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures"
                    --fixture "$<TARGET_FILE:neura_scoped_lookup_profile_tests>"
                    --work "${CMAKE_CURRENT_BINARY_DIR}/server-private-scoped-lookup-reviewed-worker-test")
                set_tests_properties(server-private-scoped-lookup-reviewed-worker PROPERTIES TIMEOUT 150 LABELS nvm-scheduler-diagnostics)
                add_test(NAME server-private-scoped-lookup-v4-escrow COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/scoped_heap_app.py" --private-lookup-v4-escrow
                    --neura "$<TARGET_FILE:neura>" --neurac "$<TARGET_FILE:neurac>"
                    --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/stdlib"
                    --fixtures "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures"
                    --fixture "$<TARGET_FILE:neura_scoped_lookup_profile_tests>"
                    --work "${CMAKE_CURRENT_BINARY_DIR}/server-private-scoped-lookup-v4-escrow-test")
                set_tests_properties(server-private-scoped-lookup-v4-escrow PROPERTIES TIMEOUT 150 LABELS nvm-scheduler-diagnostics)
                add_test(NAME server-private-scoped-lookup-controlled-permit COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/scoped_heap_app.py" --private-lookup-controlled-permit
                    --neura "$<TARGET_FILE:neura>" --neurac "$<TARGET_FILE:neurac>"
                    --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/stdlib"
                    --fixtures "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures"
                    --fixture "$<TARGET_FILE:neura_scoped_lookup_profile_tests>"
                    --work "${CMAKE_CURRENT_BINARY_DIR}/server-private-scoped-lookup-controlled-permit-test")
                set_tests_properties(server-private-scoped-lookup-controlled-permit PROPERTIES TIMEOUT 150 LABELS nvm-scheduler-diagnostics)
                add_test(NAME server-private-scoped-lookup-reviewed-prepared COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/scoped_heap_app.py" --private-lookup-reviewed-prepared
                    --neura "$<TARGET_FILE:neura>" --neurac "$<TARGET_FILE:neurac>"
                    --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/stdlib"
                    --fixtures "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures"
                    --fixture "$<TARGET_FILE:neura_scoped_lookup_profile_tests>"
                    --work "${CMAKE_CURRENT_BINARY_DIR}/server-private-scoped-lookup-reviewed-prepared-test")
                set_tests_properties(server-private-scoped-lookup-reviewed-prepared PROPERTIES TIMEOUT 150 SKIP_RETURN_CODE 77 LABELS nvm-scheduler-diagnostics)
                add_test(NAME server-private-scoped-lookup-owned-overlap COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/scoped_heap_app.py" --private-lookup-owned-overlap
                    --neura "$<TARGET_FILE:neura>" --neurac "$<TARGET_FILE:neurac>"
                    --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/stdlib"
                    --fixtures "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures"
                    --fixture "$<TARGET_FILE:neura_scoped_lookup_profile_tests>"
                    --work "${CMAKE_CURRENT_BINARY_DIR}/server-private-scoped-lookup-owned-overlap-test")
                set_tests_properties(server-private-scoped-lookup-owned-overlap PROPERTIES TIMEOUT 150 LABELS nvm-scheduler-diagnostics)
                add_test(NAME server-private-scoped-lookup-http-reset COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/scoped_heap_app.py" --private-lookup-http-reset
                    --neura "$<TARGET_FILE:neura>" --neurac "$<TARGET_FILE:neurac>"
                    --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/stdlib"
                    --fixtures "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures"
                    --fixture "$<TARGET_FILE:neura_scoped_lookup_profile_tests>"
                    --work "${CMAKE_CURRENT_BINARY_DIR}/server-private-scoped-lookup-http-reset-test")
                set_tests_properties(server-private-scoped-lookup-http-reset PROPERTIES
                    TIMEOUT 150 SKIP_RETURN_CODE 77 LABELS nvm-scheduler-diagnostics)
                add_test(NAME server-private-scoped-lookup-http-owners COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/scoped_heap_app.py" --private-lookup-http-owners
                    --neura "$<TARGET_FILE:neura>" --neurac "$<TARGET_FILE:neurac>"
                    --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/stdlib"
                    --fixtures "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures"
                    --fixture "$<TARGET_FILE:neura_scoped_lookup_profile_tests>"
                    --work "${CMAKE_CURRENT_BINARY_DIR}/server-private-scoped-lookup-http-owners-test")
                set_tests_properties(server-private-scoped-lookup-http-owners PROPERTIES
                    TIMEOUT 150 SKIP_RETURN_CODE 77 LABELS nvm-scheduler-diagnostics)
                add_test(NAME server-private-scoped-lookup-owner-exchange COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/scoped_heap_app.py" --private-lookup-owner-exchange
                    --neura "$<TARGET_FILE:neura>" --neurac "$<TARGET_FILE:neurac>"
                    --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/stdlib"
                    --fixtures "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures"
                    --fixture "$<TARGET_FILE:neura_scoped_lookup_profile_tests>"
                    --work "${CMAKE_CURRENT_BINARY_DIR}/server-private-scoped-lookup-owner-exchange-test")
                set_tests_properties(server-private-scoped-lookup-owner-exchange PROPERTIES
                    TIMEOUT 150 SKIP_RETURN_CODE 77 LABELS nvm-scheduler-diagnostics)
                add_test(NAME server-private-scoped-lookup-outer-cancel COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/scoped_heap_app.py" --private-lookup-outer-cancel
                    --neura "$<TARGET_FILE:neura>" --neurac "$<TARGET_FILE:neurac>"
                    --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/stdlib"
                    --fixtures "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures"
                    --fixture "$<TARGET_FILE:neura_scoped_lookup_profile_tests>"
                    --work "${CMAKE_CURRENT_BINARY_DIR}/server-private-scoped-lookup-outer-cancel-test")
                set_tests_properties(server-private-scoped-lookup-outer-cancel PROPERTIES
                    TIMEOUT 150 SKIP_RETURN_CODE 77 LABELS nvm-scheduler-diagnostics)
                add_test(NAME server-private-scoped-lookup-outer-overlap COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/scoped_heap_app.py" --private-lookup-outer-overlap
                    --neura "$<TARGET_FILE:neura>" --neurac "$<TARGET_FILE:neurac>"
                    --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/stdlib"
                    --fixtures "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures"
                    --fixture "$<TARGET_FILE:neura_scoped_lookup_profile_tests>"
                    --work "${CMAKE_CURRENT_BINARY_DIR}/server-private-scoped-lookup-outer-overlap-test")
                set_tests_properties(server-private-scoped-lookup-outer-overlap PROPERTIES
                    TIMEOUT 150 SKIP_RETURN_CODE 77 LABELS nvm-scheduler-diagnostics)
                add_test(NAME server-private-scoped-lookup-prepared COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/scoped_heap_app.py" --private-lookup-prepared
                    --neura "$<TARGET_FILE:neura>" --neurac "$<TARGET_FILE:neurac>"
                    --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/stdlib"
                    --fixtures "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures"
                    --fixture "$<TARGET_FILE:neura_scoped_lookup_profile_tests>"
                    --work "${CMAKE_CURRENT_BINARY_DIR}/server-private-scoped-lookup-prepared-test")
                set_tests_properties(server-private-scoped-lookup-prepared PROPERTIES
                    TIMEOUT 160 SKIP_RETURN_CODE 77 LABELS nvm-scheduler-diagnostics)
            endif()
        endif()
        if(TARGET neura-private-staged-service AND TARGET neurac)
            add_test(NAME server-private-staged-service-runner COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/scoped_heap_app.py" --private-staged-runner
                --neura "$<TARGET_FILE:neura>" --neurac "$<TARGET_FILE:neurac>"
                --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/stdlib"
                --fixtures "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures"
                --fixture "$<TARGET_FILE:neura-private-staged-service>"
                --work "${CMAKE_CURRENT_BINARY_DIR}/server-private-staged-service-test")
            set_tests_properties(server-private-staged-service-runner PROPERTIES TIMEOUT 65 SKIP_RETURN_CODE 77)
            add_test(NAME server-private-staged-service-canary COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/scoped_heap_app.py" --private-staged-canary
                --neura "$<TARGET_FILE:neura>" --neurac "$<TARGET_FILE:neurac>"
                --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/stdlib"
                --fixtures "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures"
                --fixture "$<TARGET_FILE:neura-private-staged-service>"
                --work "${CMAKE_CURRENT_BINARY_DIR}/server-private-staged-service-canary-test")
            set_tests_properties(server-private-staged-service-canary PROPERTIES TIMEOUT 95 SKIP_RETURN_CODE 77)
            add_test(NAME server-private-staged-retained-usage COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/scoped_heap_app.py" --private-staged-retained-usage
                --neura "$<TARGET_FILE:neura>" --neurac "$<TARGET_FILE:neurac>"
                --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/stdlib"
                --fixtures "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures"
                --fixture "$<TARGET_FILE:neura-private-staged-service>"
                --work "${CMAKE_CURRENT_BINARY_DIR}/server-private-staged-retained-usage-test")
            set_tests_properties(server-private-staged-retained-usage PROPERTIES TIMEOUT 95 SKIP_RETURN_CODE 77
                LABELS nvm-scheduler-diagnostics)
            if(TARGET neura-private-credited-isolated)
                add_test(NAME server-private-app-lifecycle-authority COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/scoped_heap_app.py" --private-staged-retained-usage
                    --neura "$<TARGET_FILE:neura>" --neurac "$<TARGET_FILE:neurac>"
                    --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/stdlib"
                    --fixtures "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures"
                    --fixture "$<TARGET_FILE:neura-private-staged-service>"
                    --credited-runner "$<TARGET_FILE:neura-private-credited-isolated>"
                    --work "${CMAKE_CURRENT_BINARY_DIR}/server-private-app-lifecycle-authority-test")
                set_tests_properties(server-private-app-lifecycle-authority PROPERTIES TIMEOUT 180 SKIP_RETURN_CODE 77
                    LABELS nvm-scheduler-diagnostics)
            endif()
        endif()
        if(TARGET neura_scoped_stream_loopback AND TARGET neurac)
            add_test(NAME server-scoped-stream-loopback COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/scoped_heap_app.py" --scoped-stream-v2
                --neura "$<TARGET_FILE:neura>" --neurac "$<TARGET_FILE:neurac>"
                --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/stdlib"
                --fixtures "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures"
                --fixture "$<TARGET_FILE:neura_scoped_stream_loopback>"
                --work "${CMAKE_CURRENT_BINARY_DIR}/server-scoped-stream-loopback-test")
            set_tests_properties(server-scoped-stream-loopback PROPERTIES TIMEOUT 60)
        endif()
        if(TARGET neura_prepared_outbound_stream AND TARGET neura)
            add_test(NAME server-prepared-outbound-stream COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/prepared_outbound_stream.py"
                --neura "${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
                --fixture "$<TARGET_FILE:neura_prepared_outbound_stream>"
                --source "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures/prepared-outbound-stream.nra"
                --work "${CMAKE_CURRENT_BINARY_DIR}/server-prepared-outbound-stream-test")
            set_tests_properties(server-prepared-outbound-stream PROPERTIES TIMEOUT 90 SKIP_RETURN_CODE 77 FIXTURES_REQUIRED stdlib)
        endif()
        if(TARGET neura_prepared_scoped_embedding AND TARGET neurac)
            add_test(NAME server-prepared-scoped-embedding COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/scoped_heap_app.py" --reviewed-embedding
                --neura "$<TARGET_FILE:neura>" --neurac "$<TARGET_FILE:neurac>"
                --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/stdlib"
                --fixtures "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures"
                --fixture "$<TARGET_FILE:neura_prepared_scoped_embedding>"
                --work "${CMAKE_CURRENT_BINARY_DIR}/server-prepared-scoped-embedding-test")
            set_tests_properties(server-prepared-scoped-embedding PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77)
        endif()
        if(TARGET neura_prepared_scoped_replay AND TARGET neurac)
            add_test(NAME server-prepared-scoped-replay COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/scoped_heap_app.py" --prepared-replay
                --neura "$<TARGET_FILE:neura>" --neurac "$<TARGET_FILE:neurac>"
                --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/stdlib"
                --fixtures "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/fixtures"
                --fixture "$<TARGET_FILE:neura_prepared_scoped_replay>"
                --work "${CMAKE_CURRENT_BINARY_DIR}/server-prepared-scoped-replay-test")
            set_tests_properties(server-prepared-scoped-replay PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77)
        endif()
        if(TARGET neura_sql)
            # Std.Data.Sql under the server host (docs/runtime/Sql.md): the
            # CRUD example with curl, leases, deadlines, migrations and
            # replay on SQLite; the same against PostgreSQL 16, 17 and 18 in
            # Docker, skipped without Docker or the PostgreSQL provider.
            set(NEURA_SQL_TEST_OPTIONS)
            if(neura_server_test_curl)
                list(APPEND NEURA_SQL_TEST_OPTIONS --curl "${neura_server_test_curl}")
            endif()
            if(NEURA_ENABLE_POSTGRES)
                # Leases against a real server through a faulty relay.
                add_executable(neura_sql_postgres_lease_tests tests/server/sql_postgres_lease_tests.cpp)
                target_link_libraries(neura_sql_postgres_lease_tests PRIVATE neura_sql neura_nvm Threads::Threads)
                target_include_directories(neura_sql_postgres_lease_tests PRIVATE src)
                neura_target_defaults(neura_sql_postgres_lease_tests)
                list(APPEND NEURA_SQL_TEST_OPTIONS --postgres-build --openssl "${NEURA_SERVER_TEST_OPENSSL}"
                    --lease-tests "$<TARGET_FILE:neura_sql_postgres_lease_tests>")
            endif()
            add_test(NAME server-sql COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/sql_host_test.py"
                --neura "$<TARGET_FILE:neura>" --host "$<TARGET_FILE:neura-server-host>"
                --source "${CMAKE_CURRENT_SOURCE_DIR}" --work "${CMAKE_CURRENT_BINARY_DIR}/server-sql-test"
                ${NEURA_SQL_TEST_OPTIONS})
            set_tests_properties(server-sql PROPERTIES TIMEOUT 300)
            add_test(NAME server-endpoints COMMAND "${Python3_EXECUTABLE}" -B
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/endpoints.py"
                "$<TARGET_FILE:neura>" "$<TARGET_FILE:neura-server-host>" "${CMAKE_CURRENT_SOURCE_DIR}")
            set_tests_properties(server-endpoints PROPERTIES TIMEOUT 300)
            add_test(NAME server-sessions COMMAND "${Python3_EXECUTABLE}" -B
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/sessions.py"
                "$<TARGET_FILE:neura>" "$<TARGET_FILE:neura-server-host>"
                "$<$<BOOL:${NEURA_ENABLE_SERVER_TLS}>:${NEURA_SERVER_TEST_OPENSSL}>")
            set_tests_properties(server-sessions PROPERTIES TIMEOUT 180)
            # The three suites again, served in process from event loops.
            if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
                add_test(NAME server-sql-executors COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/sql_host_test.py"
                    --neura "$<TARGET_FILE:neura>" --host "$<TARGET_FILE:neura-server-host>"
                    --source "${CMAKE_CURRENT_SOURCE_DIR}" --work "${CMAKE_CURRENT_BINARY_DIR}/server-sql-executors-test"
                    ${NEURA_SQL_TEST_OPTIONS})
                add_test(NAME server-endpoints-executors COMMAND "${Python3_EXECUTABLE}" -B
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/endpoints.py"
                    "$<TARGET_FILE:neura>" "$<TARGET_FILE:neura-server-host>" "${CMAKE_CURRENT_SOURCE_DIR}")
                add_test(NAME server-sessions-executors COMMAND "${Python3_EXECUTABLE}" -B
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/sessions.py"
                    "$<TARGET_FILE:neura>" "$<TARGET_FILE:neura-server-host>"
                    "$<$<BOOL:${NEURA_ENABLE_SERVER_TLS}>:${NEURA_SERVER_TEST_OPENSSL}>")
                set_tests_properties(server-sql-executors server-endpoints-executors server-sessions-executors
                    PROPERTIES TIMEOUT 300
                    ENVIRONMENT "NEURA_TEST_HOST_OPTIONS=--isolation=in-process --in-process-executors=2")
            endif()
            find_program(NEURA_TEST_NODE node)
            if(NEURA_TEST_NODE)
                add_test(NAME server-endpoint-replay COMMAND "${Python3_EXECUTABLE}" -B
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/endpoint_replay.py"
                    "$<TARGET_FILE:neura>" "$<TARGET_FILE:neura-server-host>" "${CMAKE_CURRENT_SOURCE_DIR}" "${NEURA_TEST_NODE}")
                set_tests_properties(server-endpoint-replay PROPERTIES TIMEOUT 120)
            endif()
            add_test(NAME server-sql-islands COMMAND "${Python3_EXECUTABLE}" -B
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/sql_islands.py"
                "$<TARGET_FILE:neura>" "$<TARGET_FILE:neura-server-host>" "${CMAKE_CURRENT_SOURCE_DIR}")
            set_tests_properties(server-sql-islands PROPERTIES TIMEOUT 300)
            add_test(NAME server-cross-features COMMAND "${Python3_EXECUTABLE}" -B
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/cross_features.py"
                "$<TARGET_FILE:neura>" "${CMAKE_CURRENT_SOURCE_DIR}")
            set_tests_properties(server-cross-features PROPERTIES TIMEOUT 300)
            add_test(NAME server-jobs-storage COMMAND "${Python3_EXECUTABLE}" -B
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/jobs_storage.py"
                "$<TARGET_FILE:neura>" "$<TARGET_FILE:neura-server-host>" "${CMAKE_CURRENT_SOURCE_DIR}")
            set_tests_properties(server-jobs-storage PROPERTIES TIMEOUT 300)
            # Registered only with the PostgreSQL provider: a build without it
            # would report the entry as skipped, which the CI report refuses.
            if(NEURA_ENABLE_POSTGRES)
                add_test(NAME server-sql-postgres COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/sql_host_test.py" --postgres
                    --neura "$<TARGET_FILE:neura>" --host "$<TARGET_FILE:neura-server-host>"
                    --source "${CMAKE_CURRENT_SOURCE_DIR}" --work "${CMAKE_CURRENT_BINARY_DIR}/server-sql-postgres-test"
                    ${NEURA_SQL_TEST_OPTIONS})
                set_tests_properties(server-sql-postgres PROPERTIES TIMEOUT 900 SKIP_RETURN_CODE 77)
            endif()
        endif()
        if(TARGET neura_http2_test_client)
            # The same suite with request() over HTTP/2 (h2c, prior knowledge).
            add_test(NAME server-host-h2c COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/server/server_host_test.py"
                --neura "$<TARGET_FILE:neura>" --host "$<TARGET_FILE:neura-server-host>"
                --source "${CMAKE_CURRENT_SOURCE_DIR}" --work "${CMAKE_CURRENT_BINARY_DIR}/server-host-h2c-test"
                ${NEURA_SERVER_HOST_TEST_OPTIONS} --protocol h2c)
            set_tests_properties(server-host-h2c PROPERTIES TIMEOUT 300)
        endif()
        if(TARGET neura_http2_test_client AND NEURA_SERVER_TEST_OPENSSL)
            # Std.Net.Http.H2's own client and server against nghttp2 (the test client and
            # neura-server-host --h2c), against each other over h2c and TLS, and against curl:
            # the server host test's curl when it has HTTP/2 (the first curl on a Windows
            # runner's PATH has none), else whichever the test finds.
            set(h2_interop_curl)
            if(neura_server_test_curl_http2)
                set(h2_interop_curl --curl "${neura_server_test_curl}")
            endif()
            add_test(NAME stdlib-net-http-h2-interop COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/stdlib/net-http-proto/h2-interop.py"
                --neura "$<TARGET_FILE:neura>" --host "$<TARGET_FILE:neura-server-host>"
                --source "${CMAKE_CURRENT_SOURCE_DIR}" --openssl "${NEURA_SERVER_TEST_OPENSSL}"
                --http2-client "$<TARGET_FILE:neura_http2_test_client>" ${h2_interop_curl})
            set_tests_properties(stdlib-net-http-h2-interop PROPERTIES TIMEOUT 300)
        endif()
    endif()
    # grpc-go 1.84's interop cases against Std.Net.Rpc, both directions (tests/interop/grpc-go). The Go peers are
    # built from the module cache only, with GOPROXY=off; without Go or the modules it reports SKIP. CI has no Go
    # module cache, and Tier 1 fails on a skipped test, so the entry is opt-in.
    option(NEURA_TEST_GRPC_GO "Register the grpc-go interop test (needs Go and the grpc-go 1.84 modules)" OFF)
    if(NEURA_TEST_GRPC_GO)
        add_test(NAME stdlib-net-rpc-grpc-go-interop COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/interop/grpc-go/run.py" --neura "$<TARGET_FILE:neura>"
            --work "${CMAKE_CURRENT_BINARY_DIR}/grpc-go-interop")
        set_tests_properties(stdlib-net-rpc-grpc-go-interop PROPERTIES TIMEOUT 900 SKIP_RETURN_CODE 77)
    endif()
    # Started TCP writes over loopback (Std.Net.TcpPending) in every tier setting, recorded and replayed: 19 programs
    # and modes, most of which write 4 MiB, each run live and replayed in five settings, 190 runs. The programs
    # build and check that data with the hex and concatenation kernels, in about 135,000 steps a run at tier 0
    # (200,000 for the continue mode, 670,000 for compute, which spins); the limit and the Windows weight come from a
    # shard that took over a minute a run when each byte was a step.
    add_test(NAME stdlib-net-tcp-started COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/stdlib/net/tcp-started.py" --neura "$<TARGET_FILE:neura>")
    set_tests_properties(stdlib-net-tcp-started PROPERTIES TIMEOUT 1800)
    # One time limit per DNS exchange over UDP and TCP against loopback peers that keep sending without answering:
    # six runs of a one-second exchange, the peers stopping after at most 16 s.
    # DNS over TLS is part of the run only in a build that has TLS: without it the client refuses the
    # transport before it connects.
    set(dns_deadline_options)
    if(NEURA_ENABLE_SERVER_TLS)
        list(APPEND dns_deadline_options --tls)
    endif()
    add_test(NAME stdlib-net-dns-deadline COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/stdlib/net-dns/deadline/deadline.py" --neura "$<TARGET_FILE:neura>"
        ${dns_deadline_options})
    set_tests_properties(stdlib-net-dns-deadline PROPERTIES TIMEOUT 300)
    # Whether a Std.Random.Random's output predicts its later output: it does
    # for from_entropy (xoshiro256**) and does not for SecureRandom.
    add_test(NAME stdlib-random-prediction COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/stdlib/random/prediction/prediction.py" --neura "$<TARGET_FILE:neura>")
    set_tests_properties(stdlib-random-prediction PROPERTIES TIMEOUT 300)
    foreach(suite IN ITEMS formatter_tests lsp_format_regressions test_protocol lsp_protocol lsp_editor_regressions lsp_parameters lsp_startup lsp_scaling laws refactor_protocol debug_protocol coverage release_gate image_inspection)
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/tooling/${suite}.py")
            add_test(NAME tooling-${suite} COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/tooling/${suite}.py" "$<TARGET_FILE:neura>")
            set_tests_properties(tooling-${suite} PROPERTIES TIMEOUT 180)
        endif()
    endforeach()
    # These two start a process per case. On the macOS runners, where starting
    # a process costs about nine times what it does on Linux, the formatter
    # suite took 128 s and the protocol suite passed its 180 s. The debugger
    # protocol suite takes 100 s in a Debug build on a Linux runner, and
    # reached 180 s on a slow one.
    foreach(suite IN ITEMS formatter_tests lsp_protocol debug_protocol)
        if(TEST tooling-${suite})
            set_tests_properties(tooling-${suite} PROPERTIES TIMEOUT 900)
        endif()
    endforeach()
    add_executable(neura_coverage_tests tests/tooling/coverage_unit.cpp)
    target_link_libraries(neura_coverage_tests PRIVATE neura_compiler)
    neura_target_defaults(neura_coverage_tests)
    # The dispatcher and its tools (docs/design/Products030.md): every command
    # directly and through neura, missing and mixed components, and the
    # build tree against an install on PATH. The mixed dispatcher claims
    # another build in its dispatch token.
    # The Windows dispatcher starts tools through tool.cpp (tool::argv_of).
    add_executable(neura_test_mixed_dispatcher src/cli/main.cpp src/cli/tool_registry.cpp
        $<$<PLATFORM_ID:Windows>:src/cli/tool.cpp>)
    target_include_directories(neura_test_mixed_dispatcher PRIVATE src "${CMAKE_CURRENT_BINARY_DIR}/generated")
    target_link_libraries(neura_test_mixed_dispatcher PRIVATE neura_platform)
    target_compile_definitions(neura_test_mixed_dispatcher PRIVATE
        "NEURA_DISPATCH_VERSION_OVERRIDE=\"neura 0.0.0-mixed (test, commit test)\"")
    set_target_properties(neura_test_mixed_dispatcher PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/test-tools")
    neura_target_defaults(neura_test_mixed_dispatcher)
    add_test(NAME tools-parity COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/dispatch.py" parity "$<TARGET_FILE_DIR:neura>")
    add_test(NAME tools-components COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/dispatch.py" components "$<TARGET_FILE_DIR:neura>"
        "$<TARGET_FILE:neura_test_mixed_dispatcher>")
    add_test(NAME tools-install COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/dispatch.py" install "${CMAKE_CURRENT_BINARY_DIR}" "${CMAKE_COMMAND}")
    set_tests_properties(tools-parity tools-components tools-install PROPERTIES TIMEOUT 600)

    add_test(NAME tooling-coverage-unit COMMAND neura_coverage_tests)
    add_executable(neura_test_output_tests tests/tooling/test_output_unit.cpp)
    target_link_libraries(neura_test_output_tests PRIVATE neura_compiler)
    neura_target_defaults(neura_test_output_tests)
    add_test(NAME tooling-test-output COMMAND neura_test_output_tests)
    # Every Neura example in the documentation is compiled or run.
    add_test(NAME doc-examples COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check-doc-examples.py"
        --neura "$<TARGET_FILE:neura>" --root "${CMAKE_CURRENT_SOURCE_DIR}"
    )
    # The Neura sources the project ships (stdlib/, examples/, templates/) are formatted: `neura fmt` changes none.
    add_test(NAME tooling-format-tree COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check-format.py"
        --neura "$<TARGET_FILE:neura>" --root "${CMAKE_CURRENT_SOURCE_DIR}"
    )
    # The agent skill's standard library signature index matches stdlib/ (prompts/generate-stdlib-api.py).
    add_test(NAME prompts-stdlib-api COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/prompts/generate-stdlib-api.py" --check
    )
    # A few generated programs, each compared across every execution mode and under limit sweeps (scripts/program-fuzz.py).
    add_test(NAME program-fuzz COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/scripts/program-fuzz.py" run
        --neura "$<TARGET_FILE:neura>" --quick --jobs 3
    )
    # The quick fuzz run takes a few minutes in a Release build. Under the
    # address and undefined-behavior sanitizers every run is several times
    # slower, so that configuration sets a longer limit.
    set(NEURA_PROGRAM_FUZZ_TEST_TIMEOUT 600 CACHE STRING
        "CTest limit, in seconds, for the program-fuzz test")
    set_tests_properties(program-fuzz PROPERTIES TIMEOUT "${NEURA_PROGRAM_FUZZ_TEST_TIMEOUT}")
    add_test(NAME nir-link COMMAND "${CMAKE_COMMAND}"
        "-DNEURA=$<TARGET_FILE:neura>"
        "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/nir-link-tests"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/nir-link.cmake"
    )

    add_test(NAME nir-library-identity COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/nir-library-identity.py" "$<TARGET_FILE:neura>"
        "${CMAKE_CURRENT_SOURCE_DIR}/stdlib")
    # The OPTN nullability metadata of an image: listed by inspect-image,
    # printed by the decompiler, ignored by the runtime, stripped and tampered.
    add_test(NAME nvr-nullability COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/nvr-nullability.py" "$<TARGET_FILE:neura>")
    # Only released versions of NeuraIR and NVR are written, and every reader
    # refuses a version that only a development build wrote.
    set(released_versions_host "")
    if(TARGET neura_launcher AND NOT WIN32)
        list(APPEND released_versions_host --native)
    endif()
    if(TARGET neura-server-host)
        list(APPEND released_versions_host "$<TARGET_FILE:neura-server-host>")
    endif()
    add_test(NAME released-format-versions COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/released-versions.py" "$<TARGET_FILE:neura>"
        "${CMAKE_CURRENT_SOURCE_DIR}" ${released_versions_host})
    # How scripts/check-equality-swap.py carries an operator's place between
    # two trees: code operators only, commit by commit.
    add_test(NAME equality-swap-check-self-test COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check-equality-swap.py" --self-test)
    # check --swap-equality, the one-shot migration of class '==' and '==='
    # (docs/lang/Neura0.3.1.md, Equality).
    add_test(NAME equality-swap-command COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/equality-swap-command.py" "$<TARGET_FILE:neura>")
    add_test(NAME nir-core-roundtrip COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/nir-core-roundtrip.py" "$<TARGET_FILE:neura>")
    # When the compiler's thread cannot reserve its stack (an address-space
    # limit of 1.5 GiB), only the commands that compile fail; the others run
    # on the calling thread. Only Linux enforces that limit.
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_test(NAME tools-compiler-stack-reserve COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/compiler-stack-reserve.py" "$<TARGET_FILE:neura>")
        set_tests_properties(tools-compiler-stack-reserve PROPERTIES TIMEOUT 300 SKIP_RETURN_CODE 77)
    endif()
    # A device, FIFO or socket named by -o is written into, and a regular file
    # is replaced whole or not at all. Windows has none of the former.
    if(NOT WIN32)
        add_test(NAME tools-output-files COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/output-files.py" "$<TARGET_FILE:neura>")
    endif()
    # The migration checker's listing comparison, on a throwaway repository
    # with this tree's standard library (scripts/check-migration-images.py).
    add_test(NAME migration-listings COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/migration-listings.py" "$<TARGET_FILE:neura>")
    # A program's own .nir builds the program: 21 programs that between them use the
    # on-demand additions of lowering to a library file that the repository's programs
    # make (tests/tools/nir-corpus-subset.py).
    add_test(NAME nir-corpus-subset COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/nir-corpus-subset.py" "$<TARGET_FILE:neura>"
        "${CMAKE_CURRENT_SOURCE_DIR}")
    set_tests_properties(nir-corpus-subset PROPERTIES TIMEOUT 900)
    # A parallel item cannot outlast the run's step limit (gap 34 of the memory-safety case).
    add_test(NAME parallel-step-clamp COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/parallel-step-clamp.py" "$<TARGET_FILE:neura>"
        "${CMAKE_CURRENT_SOURCE_DIR}")
    # And a parallel item cannot hold more heap than the run has left (gap 35).
    add_test(NAME parallel-heap-clamp COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/parallel-heap-clamp.py" "$<TARGET_FILE:neura>")

    add_test(NAME typed-numeric-literals COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/expressions/typed-numeric-literals.py" "$<TARGET_FILE:neura>")

    add_test(NAME nil-conditions COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/expressions/nil_conditions.py" "$<TARGET_FILE:neura>")
    # Each way E0592 offers to read a member of an optional checks once applied.
    add_test(NAME optional-member-help COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/expressions/optional-member-help.py" "$<TARGET_FILE:neura>"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/expressions/optional-member-help")
    # What E0597 and E0413 offer at an equality checks once applied or
    # written out; E0413 at an instance names its instantiation; an operand
    # on an `equals` fallback is lowered once.
    add_test(NAME equality-help COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/expressions/equality-help.py" "$<TARGET_FILE:neura>")

    # Grouped parameters and the constructor shorthand build the image of
    # their written-out form (docs/design/Parameters030.md).
    add_test(NAME parameters-equivalence COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/parameters/equivalence.py" "$<TARGET_FILE:neura>"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/parameters/equivalence")
    # Its borrow-* programs run at every tier and with native code on and off.
    set_tests_properties(parameters-equivalence PROPERTIES TIMEOUT 1200)
    # One place passed to two borrows of one call through a forged .nir
    # (Types.md, Exclusivity): accepted, and the same values in every mode.
    add_test(NAME parameters-borrow-forgery COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/parameters/borrow-forgery.py" "$<TARGET_FILE:neura>")
    set_tests_properties(parameters-borrow-forgery PROPERTIES TIMEOUT 300)
    # Two components of one record forged into one, and component borrows
    # through a module imported from .nir: hand-computed values in every mode.
    add_test(NAME parameters-borrow-component-nir COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/parameters/borrow-component-nir.py" "$<TARGET_FILE:neura>")
    set_tests_properties(parameters-borrow-component-nir PROPERTIES TIMEOUT 300)
    # Programs of the matching milestone (docs/design/Matching030.md), each
    # run in every build route at the default tier and at tier 0.
    add_test(NAME matching-programs COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/matching/programs.py" "$<TARGET_FILE:neura>"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/matching/programs")
    set_tests_properties(matching-programs PROPERTIES TIMEOUT 360)
    # Coverage and reachability of the patterns of `match` (docs/lang/
    # Types.md, Match), table-driven: each row a subject type and its arms,
    # with the diagnostic and the value it names, or none.
    add_test(NAME matching-coverage COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/matching/coverage.py" "$<TARGET_FILE:neura>")
    # Damaged, wide and many matches end with diagnostics, never a crash.
    add_test(NAME matching-hostile COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/matching/hostile.py" "$<TARGET_FILE:neura>")
    set_tests_properties(matching-hostile PROPERTIES TIMEOUT 900)
    # A forged module brings an exhaustive match a value no arm matches: it
    # traps with a reason at every tier.
    add_test(NAME matching-forged COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/matching/forged.py" "$<TARGET_FILE:neura>")
    # Programs of the lifetime milestone (docs/design/Lifetime030.md), each
    # in every build and execution mode with the same output, steps and peak
    # cells, and their NeuraIR version. Give every fixture an independent
    # entry so CTest can schedule the full checks in parallel.
    set(NEURA_LIFETIME_PROGRAMS_TEST_TIMEOUT 900 CACHE STRING
        "CTest limit, in seconds, for each lifetime program test")
    set(lifetime_programs_dir "${CMAKE_CURRENT_SOURCE_DIR}/tests/lifetime/programs")
    file(GLOB lifetime_program_outputs CONFIGURE_DEPENDS LIST_DIRECTORIES false "${lifetime_programs_dir}/*.expected")
    if(NOT lifetime_program_outputs)
        message(FATAL_ERROR "No lifetime program fixtures in ${lifetime_programs_dir}")
    endif()
    foreach(output IN LISTS lifetime_program_outputs)
        get_filename_component(fixture "${output}" NAME_WLE)
        add_test(NAME "lifetime-programs-${fixture}" COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/lifetime/programs.py" "$<TARGET_FILE:neura>"
            "${lifetime_programs_dir}" "${fixture}")
        # Seed first-run scheduling with the recent whole-suite average per program.
        set_tests_properties("lifetime-programs-${fixture}" PROPERTIES
            TIMEOUT "${NEURA_LIFETIME_PROGRAMS_TEST_TIMEOUT}" COST 60)
    endforeach()
    # E0475 and E0550 when a program is built from a .nir module whose call
    # was retargeted after lowering checked it.
    add_test(NAME lifetime-nir-checks COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/lifetime/nir_checks.py" "$<TARGET_FILE:neura>")
    # The modules that name no class, interface or `any` are written as the
    # lowest NeuraIR minor their operations need, 1.14 for a cleanup.
    add_test(NAME lifetime-nir-minimum COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/lifetime/programs.py" "$<TARGET_FILE:neura>"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/lifetime/minimum" --minimum)
    add_test(NAME matching-nir COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/matching/nir_versions.py" "$<TARGET_FILE:neura>"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/matching/programs")
    # Records, copies, property contracts, static requirements and derivation
    # (docs/design/Records030.md): generated members against their written-out
    # forms, behaviour in every build and tier, and the NeuraIR boundary.
    add_test(NAME records-equivalence COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/parameters/equivalence.py" "$<TARGET_FILE:neura>"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/records/equivalence")
    set_tests_properties(records-equivalence PROPERTIES TIMEOUT 2400)
    # The 0.3.0 expression forms (docs/design/Expressions030.md) against the
    # forms they are written out to, and programs that use them.
    add_test(NAME expressions-equivalence COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/parameters/equivalence.py" "$<TARGET_FILE:neura>"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/expressions/equivalence")
    # The sanitizer jobs raise it: under them the suite took 1,488 s of its
    # 1,800 on main (Tier 2 run 45059023902) and reached the limit once its
    # corpus had grown (run 46190293612).
    set(NEURA_EXPRESSIONS_EQUIVALENCE_TEST_TIMEOUT 300 CACHE STRING
        "Time limit in seconds of the expressions-equivalence test, before NEURA_TEST_TIMEOUT_SCALE")
    set_tests_properties(expressions-equivalence PROPERTIES TIMEOUT "${NEURA_EXPRESSIONS_EQUIVALENCE_TEST_TIMEOUT}")
    # A test of an optional class reference costs what the same dispatch on
    # a two-word enum does, in exact tier-0 steps.
    add_test(NAME expressions-optional-steps COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/expressions/optional-steps.py" "$<TARGET_FILE:neura>")
    # Collection programs (docs/lang/Collections.md), each in every tier,
    # with the JIT on and off, optimized or not, and from a .nir module.
    add_test(NAME collections-equivalence COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/parameters/equivalence.py" "$<TARGET_FILE:neura>"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/collections/equivalence" --every-mode)
    set_tests_properties(collections-equivalence PROPERTIES TIMEOUT 600)
    add_test(NAME collections-tables COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/collections/tables.py" "$<TARGET_FILE:neura>")
    # Equality (docs/lang/Types.md, Equality): each row of the table, in
    # every tier, with the JIT on and off, optimized or not, and from a .nir
    # module, including an 'equals' with an effect, one false for the same
    # object and one that traps, and map and set keys.
    add_test(NAME equality-equivalence COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/parameters/equivalence.py" "$<TARGET_FILE:neura>"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/equality" --every-mode)
    set_tests_properties(equality-equivalence PROPERTIES TIMEOUT 300)
    # equivalence.py runs up to four commands at a time (JOBS).
    set_tests_properties(tags-step-limits parameters-equivalence records-equivalence expressions-equivalence
        collections-equivalence equality-equivalence PROPERTIES PROCESSORS 4)
    # Building, lookup, iteration and removal grow linearly, by step counts.
    add_test(NAME collections-scale COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/collections/scale.py" "$<TARGET_FILE:neura>")
    set_tests_properties(collections-scale PROPERTIES TIMEOUT 300)
    add_test(NAME expressions-nil-narrowing COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/expressions/nil-narrowing.py" "$<TARGET_FILE:neura>"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/expressions/nil-narrowing.nra")
    # The one-word optional: the same image from source and through .nir.
    add_test(NAME expressions-optional-layout COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/expressions/optional-layout.py" "$<TARGET_FILE:neura>")
    set_tests_properties(expressions-optional-layout PROPERTIES TIMEOUT 300)
    add_test(NAME expressions-nil-loop-scaling COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/expressions/nil-loop-scaling.py" "$<TARGET_FILE:neura>")
    add_test(NAME expressions-optional-scaling COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/expressions/optional-scaling.py" "$<TARGET_FILE:neura>")
    add_test(NAME stdlib-modules-check COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/stdlib/modules-check.py" "$<TARGET_FILE:neura>"
        "${CMAKE_CURRENT_SOURCE_DIR}/stdlib")
    # A range literal as a for-each source is counted without a region.
    add_test(NAME expressions-range-loop-stack COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/expressions/range-loop-stack.py" "$<TARGET_FILE:neura>")
    set_tests_properties(expressions-range-loop-stack PROPERTIES TIMEOUT 300)
    # A string join tree is one join: order, heap limit, steps, IR, static constants.
    add_test(NAME expressions-string-joins COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/expressions/string-joins.py" "$<TARGET_FILE:neura>")
    set_tests_properties(expressions-string-joins PROPERTIES TIMEOUT 300)
    # A large slice or decoded list whose source a collection takes meanwhile.
    add_test(NAME expressions-collected-slices COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/expressions/collected-slices.py" "$<TARGET_FILE:neura>")
    set_tests_properties(expressions-collected-slices PROPERTIES TIMEOUT 300)
    # The character type: literals, conversions, ranges, the companion and
    # collections, in every tier, optimized or not and through `.nir`.
    add_test(NAME expressions-characters COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/expressions/characters.py" "$<TARGET_FILE:neura>")
    set_tests_properties(expressions-characters PROPERTIES TIMEOUT 600)
    # A returned conditional runs as a return in each arm (steps, slots, exits).
    add_test(NAME expressions-returned-conditionals COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/expressions/returned-conditionals.py" "$<TARGET_FILE:neura>")
    set_tests_properties(expressions-returned-conditionals PROPERTIES TIMEOUT 300)
    # An interpolation without format specifications is its pieces joined: the
    # formatter's text in every tier, built optimized and not.
    add_test(NAME expressions-interpolation-text COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/expressions/interpolation-text.py" "$<TARGET_FILE:neura>")
    set_tests_properties(expressions-interpolation-text PROPERTIES TIMEOUT 300)
    # Calls of private members run the member they name, in every tier, from
    # source and through emit-ir, and an old .nir module keeps its bytes.
    add_test(NAME calls-private-members COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/calls/private-members.py" "$<TARGET_FILE:neura>")
    set_tests_properties(calls-private-members PROPERTIES TIMEOUT 300)
    # Multiple declarations and multiple assignment: the order of their
    # phases and stores, in every build and tier (CoreLanguage.md).
    add_test(NAME expressions-multiple-assignment COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/expressions/multiple-assignment.py" "$<TARGET_FILE:neura>")
    set_tests_properties(expressions-multiple-assignment PROPERTIES TIMEOUT 600)
    # Multiple declarations and assignments at scale: thousands of names and
    # places, nesting limits, and every prefix of the forms.
    add_test(NAME expressions-multiple-assignment-scale COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/expressions/multiple-assignment-scale.py" "$<TARGET_FILE:neura>")
    set_tests_properties(expressions-multiple-assignment-scale PROPERTIES TIMEOUT 600)
    add_test(NAME records-boundary COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/records/records.py" "$<TARGET_FILE:neura>")
    set_tests_properties(records-boundary PROPERTIES TIMEOUT 900)
    # A field read before construction assigns it, forged into a .nir
    # artifact, traps at run time in every build and tier.
    add_test(NAME records-forged-initializer-order COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/records/forged-initializer-order.py" "$<TARGET_FILE:neura>")
    set_tests_properties(records-forged-initializer-order PROPERTIES TIMEOUT 300)
    add_test(NAME records-codecs COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/records/codecs.py" "$<TARGET_FILE:neura>")
    set_tests_properties(records-codecs PROPERTIES TIMEOUT 900)
    # The file prefix check and the use of a path are one resolution: a link
    # swapped in after the check is refused (docs/runtime/NVM.md, "File
    # services"). Windows keeps a residual race, so it does not run there.
    if(NOT WIN32)
        add_test(NAME fs-prefix-race COMMAND "${Python3_EXECUTABLE}" -I
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/fs-race/fs_prefix_race.py" "$<TARGET_FILE:neura>")
        set_tests_properties(fs-prefix-race PROPERTIES TIMEOUT 600)
    endif()
    # Peer-chosen keys in maps ordered by key: steps do not depend on hash
    # codes (docs/lang/Stdlib.md, Json, InMemoryRateStore, TokenBucketLimiter).
    add_test(NAME stdlib-colliding-keys COMMAND "${Python3_EXECUTABLE}" -I
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/stdlib-scale/colliding_keys.py" "$<TARGET_FILE:neura>")
    set_tests_properties(stdlib-colliding-keys PROPERTIES TIMEOUT 600)
    # The steps that a removal from a hash collection spends on finding its slot.
    add_test(NAME stdlib-hash-release-steps COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/stdlib/hash-core/release-steps.py" "$<TARGET_FILE:neura>")
    set_tests_properties(stdlib-hash-release-steps PROPERTIES TIMEOUT 300)
    # The order of a sequence's callbacks and of the trap for a changed list
    # source, against a model (docs/lang/Stdlib.md, section 9.12).
    add_test(NAME stdlib-sequence-order COMMAND "${Python3_EXECUTABLE}" -I
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/stdlib/sequence/order/order.py" --neura "$<TARGET_FILE:neura>")
    set_tests_properties(stdlib-sequence-order PROPERTIES TIMEOUT 300)
    # Std.Reflect (docs/design/Reflect030.md) in every build, from .nir, without
    # names, deterministically, and across a .nir module.
    add_test(NAME reflect-boundary COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/reflect/reflect.py" "$<TARGET_FILE:neura>")
    set_tests_properties(reflect-boundary PROPERTIES TIMEOUT 2400)
    # Every constant default of a program's records, at many sizes of the program.
    add_test(NAME reflect-many-defaults COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/reflect/many-defaults.py" "$<TARGET_FILE:neura>")
    set_tests_properties(reflect-many-defaults PROPERTIES TIMEOUT 600)
    add_test(NAME reflect-json-bridge-check COMMAND "$<TARGET_FILE:neura>" check --warn-library
        "${CMAKE_CURRENT_SOURCE_DIR}/stdlib/std/reflect/codec/json-bridge.nra")
    set(NEURA_POINTER_NATIVE_TEST)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
        set(NEURA_POINTER_NATIVE_TEST --native)
    endif()
    add_test(NAME pointer-qualification COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/pointer/qualify.py" "$<TARGET_FILE:neura>"
        ${NEURA_POINTER_NATIVE_TEST})
    # The sanitizer jobs raise it: the suite takes about 145 s in a Linux x86-64 Release build (PR 58,
    # Tier 1 run 46278084669) and passed its scaled 1,800 s under the sanitizers only before UniquePointer
    # added its cases (Tier 2 runs 46275845565 and 46302333378).
    set(NEURA_POINTER_QUALIFICATION_TEST_TIMEOUT 300 CACHE STRING
        "Time limit in seconds of the pointer-qualification test, before NEURA_TEST_TIMEOUT_SCALE")
    set_tests_properties(pointer-qualification PROPERTIES TIMEOUT "${NEURA_POINTER_QUALIFICATION_TEST_TIMEOUT}")
    add_test(NAME pointer-unused-import COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/pointer/unused-import.py" "$<TARGET_FILE:neura>")
    # Shared pointer state is changed only before a method's first poll
    # (docs/lang/Neura0.3.1.md, SharedPointer; docs/IrOptimization.md).
    add_test(NAME pointer-polls COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/pointer/polls.py" "$<TARGET_FILE:neura>")
    add_test(NAME expressions-nil-elision COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/expressions/nil-elision.py" "$<TARGET_FILE:neura>"
        ${NEURA_POINTER_NATIVE_TEST})
    set_tests_properties(expressions-nil-elision PROPERTIES TIMEOUT 300)

    # The compile-time check of interpolated strings agrees with the
    # formatting library on a corpus of specifications (docs/design/Calls030.md).
    add_test(NAME calls-format-corpus COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/calls/format_corpus.py" "$<TARGET_FILE:neura>")
    set_tests_properties(calls-format-corpus PROPERTIES TIMEOUT 300)

    # The NVR class hook operations in every execution mode, the loader's
    # rejections, and the assembler and decompiler (docs/design/Hooks030.md).
    add_test(NAME hook-operations COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/backend/hooks/operations.py" "$<TARGET_FILE:neura>"
        "${CMAKE_CURRENT_SOURCE_DIR}")
    set_tests_properties(hook-operations PROPERTIES TIMEOUT 300)

    # The reference state forms of class hooks in images of NVR 1.8 and 1.9: the
    # loader's refusals, and the run-time policy cast and fallback reads in
    # every execution mode.
    add_test(NAME hook-forms COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/backend/hooks/forms.py" "$<TARGET_FILE:neura>"
        "${CMAKE_CURRENT_SOURCE_DIR}")
    set_tests_properties(hook-forms PROPERTIES TIMEOUT 300)

    # A class hook image in the 0.3.0 format (NVR 1.9) still runs in every
    # execution mode and reads in the tools (docs/runtime/NVR.md, Class hooks).
    add_test(NAME released-hooks030 COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/backend/released/hooks030.py" "$<TARGET_FILE:neura>"
        "${CMAKE_CURRENT_SOURCE_DIR}")
    set_tests_properties(released-hooks030 PROPERTIES TIMEOUT 300)

    add_executable(neura_island_lexer_tests tests/lexer/html_island_tests.cpp)
    target_link_libraries(neura_island_lexer_tests PRIVATE neura_compiler)
    neura_target_defaults(neura_island_lexer_tests)
    add_test(NAME lexer-islands COMMAND neura_island_lexer_tests)

    add_executable(neura_html_template_tests tests/parser/html_template_tests.cpp)
    target_link_libraries(neura_html_template_tests PRIVATE neura_compiler)
    neura_target_defaults(neura_html_template_tests)
    add_test(NAME parser-html-templates COMMAND neura_html_template_tests)

    add_executable(neura_css_stylesheet_tests tests/parser/css_stylesheet_tests.cpp)
    target_link_libraries(neura_css_stylesheet_tests PRIVATE neura_compiler)
    neura_target_defaults(neura_css_stylesheet_tests)
    add_test(NAME parser-css-stylesheets COMMAND neura_css_stylesheet_tests)

    add_test(NAME app-html-typed COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/apps/html/typed.py" "$<TARGET_FILE:neura>")
    set_tests_properties(app-html-typed PROPERTIES TIMEOUT 180)
    add_test(NAME app-typed-routes COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/apps/html/routes.py" "$<TARGET_FILE:neura>")
    set_tests_properties(app-typed-routes PROPERTIES TIMEOUT 180)
    add_test(NAME app-frozen-storage COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/apps/frozen/storage.py" "$<TARGET_FILE:neura>")
    set_tests_properties(app-frozen-storage PROPERTIES TIMEOUT 180)
    add_test(NAME app-ui-retained COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/apps/ui/retained.py" "$<TARGET_FILE:neura>")
    set_tests_properties(app-ui-retained PROPERTIES TIMEOUT 180)
    add_test(NAME app-html-styles COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/apps/html/styles.py" "$<TARGET_FILE:neura>")
    set_tests_properties(app-html-styles PROPERTIES TIMEOUT 180)
    add_test(NAME app-ui-reconcile COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/apps/ui-ops/reconcile.py" "$<TARGET_FILE:neura>")
    set_tests_properties(app-ui-reconcile PROPERTIES TIMEOUT 1500)
    add_test(NAME app-ui-trace COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/apps/ui-ops/trace.py" "$<TARGET_FILE:neura>")
    set_tests_properties(app-ui-trace PROPERTIES TIMEOUT 180)
    # The browser DOM host's copy of the template checker's rules must equal the checker's.
    add_test(NAME app-ui-host-rules COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/apps/ui-ops/host-rules.py")
    set_tests_properties(app-ui-host-rules PROPERTIES TIMEOUT 60)
    # The attribute cases the browser DOM adapter also runs (tests/apps/ui-ops/attribute-cases.json), through
    # neura check.
    add_test(NAME app-ui-attribute-cases COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/apps/ui-ops/attribute-cases.py" --neura "$<TARGET_FILE:neura>")
    set_tests_properties(app-ui-attribute-cases PROPERTIES TIMEOUT 300)
    # The browser DOM adapter's batch validation in Node, on the same cases and its own checks
    # (tests/apps/ui-ops/host-node-test.mjs); registered wherever Node is found.
    find_program(NEURA_TEST_NODE node)
    if(NEURA_TEST_NODE)
        add_test(NAME app-ui-host-node COMMAND "${NEURA_TEST_NODE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/apps/ui-ops/host-node-test.mjs")
        set_tests_properties(app-ui-host-node PROPERTIES TIMEOUT 120)
        add_test(NAME app-web-stream-node COMMAND "${NEURA_TEST_NODE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/apps/web/stream-test.mjs")
        set_tests_properties(app-web-stream-node PROPERTIES TIMEOUT 30)
        # The bytes of event batches and of answers to host requests (docs/runtime/Providers.md).
        add_test(NAME app-web-wire-node COMMAND "${NEURA_TEST_NODE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/apps/web/wire-node-test.mjs")
        set_tests_properties(app-web-wire-node PROPERTIES TIMEOUT 60)
    endif()
    add_test(NAME app-ui-model-host-events COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/apps/ui/model-host-events.py" "$<TARGET_FILE:neura>")
    set_tests_properties(app-ui-model-host-events PROPERTIES TIMEOUT 60)
    # A Neura application in headless Chromium and Firefox through Std.Web.mount. It needs the browser
    # runtime of the wasm-runtime preset (configure with -DNEURA_WASM_HOST=ON, build the neura_wasm target),
    # Node, and the browsers. The two checks are registered only when that runtime exists when this build
    # is configured, so that a build without it does not report them as skipped (CI refuses skipped tests);
    # without Node or a browser they are still skipped. NEURA_TEST_BROWSERS names the browsers, by name on
    # PATH or by path; when it is set (Windows CI names Edge and Chrome), each must be found, and a missing
    # one fails the checks instead of being left out.
    set(NEURA_WEB_RUNTIME_DIR "${CMAKE_CURRENT_SOURCE_DIR}/build/wasm-runtime" CACHE PATH
        "Directory holding nvm.wasm and nvm.mjs for the browser checks")
    set(NEURA_TEST_BROWSERS "" CACHE STRING
        "Browsers for the web checks, a list of names or paths (default: chromium and firefox, as found)")
    set(neura_web_browser_args)
    if(NEURA_TEST_BROWSERS)
        foreach(browser IN LISTS NEURA_TEST_BROWSERS)
            list(APPEND neura_web_browser_args --browser "${browser}")
        endforeach()
        set(neura_web_require_browsers --require-all-browsers)
    else()
        set(neura_web_browser_args --browser chromium --browser firefox)
        set(neura_web_require_browsers)
    endif()
    if(EXISTS "${NEURA_WEB_RUNTIME_DIR}/nvm.wasm")
        add_test(NAME app-web-browser COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/apps/web/app-check.py" --neura "$<TARGET_FILE:neura>"
            --wasm "${NEURA_WEB_RUNTIME_DIR}" ${neura_web_browser_args} ${neura_web_require_browsers})
        set_tests_properties(app-web-browser PROPERTIES TIMEOUT 300 SKIP_RETURN_CODE 77)
        # The front end of examples/apps/web-backend calling the server image of examples/server through a
        # proxy; it also needs neura-server-host beside neura, and is skipped without it.
        add_test(NAME app-web-backend COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/apps/web/backend-check.py" --neura "$<TARGET_FILE:neura>"
            --wasm "${NEURA_WEB_RUNTIME_DIR}" ${neura_web_browser_args} ${neura_web_require_browsers}
            $<$<TARGET_EXISTS:neura_sql>:--sessions> COMMAND_EXPAND_LISTS)
        set_tests_properties(app-web-backend PROPERTIES TIMEOUT 300 SKIP_RETURN_CODE 77)
        # The reference project's page from `neura build --target web` and from `neura dev` of the installed
        # SDK (the stdlib-install fixture), at a deep path and with a wrong media type for nvm.wasm
        # (tests/project/browser-check.py).
        add_test(NAME project-web-browser COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/project/browser-check.py"
            --neura "${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            --wasm "${NEURA_WEB_RUNTIME_DIR}" ${neura_web_browser_args} ${neura_web_require_browsers})
        set_tests_properties(project-web-browser PROPERTIES FIXTURES_REQUIRED stdlib)
        set_tests_properties(project-web-browser PROPERTIES TIMEOUT 600 SKIP_RETURN_CODE 77)
    endif()
    # The DOM adapter (hosts/web/dom.mjs) on the operation corpus, the attribute cases and its own tests
    # (tests/apps/ui-ops/dom-test.mjs). It needs no runtime, only the browsers, so it is registered exactly when
    # NEURA_TEST_BROWSERS names them, and each must be found.
    if(NEURA_TEST_BROWSERS)
        add_test(NAME app-ui-dom-browser COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/apps/ui-ops/browser.py"
            ${neura_web_browser_args} ${neura_web_require_browsers})
        set_tests_properties(app-ui-dom-browser PROPERTIES TIMEOUT 300 SKIP_RETURN_CODE 77)
    endif()

    # Diagnostics: the core's unit tests, and one UI test per area under
    # tests/ui that compares rendered errors and applied fixes.
    add_executable(neura_diagnostic_tests tests/diagnostics/unit_tests.cpp)
    target_link_libraries(neura_diagnostic_tests PRIVATE neura_compiler)
    neura_target_defaults(neura_diagnostic_tests)
    foreach(suite IN ITEMS sink source-map render width edits)
        add_test(NAME diagnostics-unit-${suite} COMMAND neura_diagnostic_tests ${suite})
    endforeach()
    # The fix-it machinery through the compiler's own commands: lowering goes
    # on after a retired form, and check --fix applies what it reports.
    add_executable(neura_fix_tests tests/diagnostics/fix_tests.cpp)
    target_link_libraries(neura_fix_tests PRIVATE neura_cli_sdk)
    neura_target_defaults(neura_fix_tests)
    foreach(suite IN ITEMS retired choose library report options endings)
        add_test(NAME diagnostics-fix-${suite} COMMAND neura_fix_tests ${suite})
    endforeach()
    file(GLOB neura_ui_areas CONFIGURE_DEPENDS LIST_DIRECTORIES true "${CMAKE_CURRENT_SOURCE_DIR}/tests/ui/*")
    foreach(area_dir IN LISTS neura_ui_areas)
        if(IS_DIRECTORY "${area_dir}")
            get_filename_component(area "${area_dir}" NAME)
            add_test(NAME ui-${area} COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/scripts/ui-test.py" --neura "$<TARGET_FILE:neura>" "${area_dir}")
        endif()
    endforeach()
    # Type arguments that grow at each instantiation are E0808 at once. Before
    # the size bound, `neura check` of this test never finished and `neura
    # build` grew past 2 GB, so it has a short limit of its own.
    add_test(NAME specialization-growing-arguments COMMAND neura check
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/ui/types/polymorphic-doubling.nra")
    set_tests_properties(specialization-growing-arguments PROPERTIES
        PASS_REGULAR_EXPRESSION "error\\[E0808\\]" TIMEOUT 60)
    # The same growth inside a generic wrapper: an instance counts with its
    # own type arguments. Before, these ran out of memory or printed a type
    # name of hundreds of megabytes; no line of the message is that long now.
    foreach(wrapper IN ITEMS wide wider tuple)
        add_test(NAME specialization-growing-wrapper-${wrapper} COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/diagnostics/bounded_error.py" "$<TARGET_FILE:neura>"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/ui/types/polymorphic-wrapper-${wrapper}.nra" E0808)
        set_tests_properties(specialization-growing-wrapper-${wrapper} PROPERTIES TIMEOUT 30)
    endforeach()
    # Whether a type holds frame storage (E0473, E0477) is answered once per
    # enum. Following each payload to a fixed depth took minutes on this test.
    add_test(NAME lifetime-wide-recursive-enum COMMAND neura check
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/ui/lifetime/accepted-wide-recursive-enum.nra")
    set_tests_properties(lifetime-wide-recursive-enum PROPERTIES TIMEOUT 30)
    # The language's nesting limits (docs/lang/CoreLanguage.md, "Limits"): the
    # largest accepted and the smallest rejected program of each, and each
    # shape far past its limit through check, build, fmt, test and the
    # language server, which before crashed with a host stack overflow. The
    # script generates every input.
    add_test(NAME nesting-limits COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/diagnostics/nesting_limits.py" "$<TARGET_FILE:neura>" --tools)
    set_tests_properties(nesting-limits PROPERTIES TIMEOUT 1200)
    # Checks and fixes do work linear in the number of sites, counted exactly by
    # the compiler (util/work_counts.hpp) at three sizes: '&' marks, E0286, E0287
    # and E0288 fixes, character literals, listed imports and array literals; and
    # literals and patterns nested 500, 1,000 and 2,000 deep, in work quadratic in
    # the depth.
    add_test(NAME diagnostics-fix-scale COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/diagnostics/fix_scale.py" "$<TARGET_FILE:neura>")
    set_tests_properties(diagnostics-fix-scale PROPERTIES TIMEOUT 3600)
    # The header-or-body decision of a class (docs/lang/Types.md, Class
    # headers): groups written to confuse it, a header cut off after every
    # token, and the growth of the decision and of E0296 with the input.
    add_test(NAME class-headers COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/diagnostics/class_headers.py" "$<TARGET_FILE:neura>")
    set_tests_properties(class-headers PROPERTIES TIMEOUT 300)
    # Conformances, the retired 'let.as' (E0223) and arguments that relied on
    # the implicit conversion (E0584) check and fix in time linear in their
    # sites; an argument past the nesting limit and every prefix of a short
    # file end normally.
    add_test(NAME diagnostics-conversion-scale COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/diagnostics/conversion_scale.py" "$<TARGET_FILE:neura>")
    set_tests_properties(diagnostics-conversion-scale PROPERTIES TIMEOUT 900)
    # Whether value members support an enum is decided once per enum. On
    # these 42 enums held by value in layers, following each path took
    # minutes in `neura build`.
    add_test(NAME value-members-layered-enums COMMAND neura build
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/backend/programs/recursive-enum-layers.nra"
        -o "${CMAKE_CURRENT_BINARY_DIR}/recursive-enum-layers.nvr")
    set_tests_properties(value-members-layered-enums PROPERTIES TIMEOUT 60)
    foreach(feature generic induction invariants rejections)
        add_test(NAME laws-${feature} COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/laws/${feature}.py" "$<TARGET_FILE:neura>")
    endforeach()
    add_test(NAME module-certified COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/modules/certified.py" "$<TARGET_FILE:neura>")
    set_tests_properties(module-certified PROPERTIES TIMEOUT 300)
    add_test(NAME laws-qualification COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/laws/qualification.py" "$<TARGET_FILE:neura>")
    add_test(NAME laws-proof-core COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/laws/proof-core.py" "$<TARGET_FILE:neura>")
    # A forged `.nir` cannot prove a law past a reachable unmatched-arm trap.
    add_test(NAME laws-forged-match COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/laws/forged-match.py" "$<TARGET_FILE:neura>")
    set_tests_properties(laws-forged-match PROPERTIES TIMEOUT 600)
    add_test(NAME laws-ordered-quantifiers COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/laws/ordered-quantifiers.py" "$<TARGET_FILE:neura>")
    add_test(NAME laws-class-existentials COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/laws/class-existentials.py" "$<TARGET_FILE:neura>")

    add_executable(neura_ir_tests
        tests/ir-optimization/behavior_tests.cpp
        tests/ir-optimization/concurrency_support.cpp
        tests/ir-optimization/concurrency_tests.cpp
        tests/ir-optimization/containment_tests.cpp
        tests/ir-optimization/storage_tests.cpp
        tests/ir-optimization/summaries_tests.cpp
        tests/ir-optimization/main.cpp
        tests/ir-optimization/pass_tests.cpp
        tests/ir-optimization/structure_tests.cpp
        tests/ir-optimization/support.cpp
        tests/ir-optimization/verifier_tests.cpp
    )
    target_link_libraries(neura_ir_tests PRIVATE neura_compiler)
    target_include_directories(neura_ir_tests PRIVATE tests)
    neura_target_defaults(neura_ir_tests)

    # Each suite is a separate test, so a failure names the kind of evidence
    # that broke.
    foreach(suite IN ITEMS structure verifier behavior concurrency)
        add_test(NAME ir-optimization-${suite}
            COMMAND neura_ir_tests ${suite} "${CMAKE_CURRENT_SOURCE_DIR}")
    endforeach()

    # The x86-64 encoder of tier 3 (src/jit/x64.cpp): every instruction form
    # against an assembler's bytes, labels and relaxation, and small functions
    # run on x86-64 Linux. It links the runtime for jit::Program only.
    add_executable(neura_x64_tests tests/jit/x64_tests.cpp)
    target_link_libraries(neura_x64_tests PRIVATE neura_nvm)
    target_include_directories(neura_x64_tests PRIVATE tests)
    neura_target_defaults(neura_x64_tests)
    add_test(NAME backend-x64 COMMAND neura_x64_tests)

    # The register allocator of tier 3 (src/jit/regalloc.cpp) and its
    # independent checker (src/jit/mir_check.cpp): hand-built functions,
    # random functions checked by the checker and allocated twice for
    # determinism, the move sequencer, and allocations the checker must reject.
    add_executable(neura_regalloc_tests tests/jit/regalloc_tests.cpp)
    target_link_libraries(neura_regalloc_tests PRIVATE neura_nvm)
    target_include_directories(neura_regalloc_tests PRIVATE tests)
    neura_target_defaults(neura_regalloc_tests)
    add_test(NAME backend-regalloc COMMAND neura_regalloc_tests)

    # The NVR image fuzzer (tests/fuzz/README.md, docs/design/MemorySafety031.md):
    # this entry replays its minimized corpus in every tier; campaigns, which
    # mutate images in child processes, run by hand in a sanitized build.
    add_executable(neura_image_fuzz tests/fuzz/image_fuzz.cpp)
    target_link_libraries(neura_image_fuzz PRIVATE neura_nvm)
    target_include_directories(neura_image_fuzz PRIVATE tests)
    neura_target_defaults(neura_image_fuzz)
    add_test(NAME image-fuzz-corpus COMMAND neura_image_fuzz replay "${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/corpus")
    # Managed list runs batched and element by element, on mutants of the
    # append-run seeds (tests/fuzz/README.md).
    add_test(NAME image-fuzz-append-runs COMMAND ${CMAKE_COMMAND}
        "-DNEURA=$<TARGET_FILE:neura>"
        "-DFUZZ=$<TARGET_FILE:neura_image_fuzz>"
        "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
        "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/image-fuzz-append-runs"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/append-runs.cmake")

    if(NOT EMSCRIPTEN)
        add_executable(neura_concurrent_trace_test tests/backend/concurrent_trace_test.cpp)
        target_include_directories(neura_concurrent_trace_test PRIVATE src)
        target_link_libraries(neura_concurrent_trace_test PRIVATE Threads::Threads)
        neura_target_defaults(neura_concurrent_trace_test)
        add_test(NAME backend-concurrent-trace COMMAND neura_concurrent_trace_test)
        add_executable(neura_concurrent_heap_test tests/backend/concurrent_heap_test.cpp)
        target_include_directories(neura_concurrent_heap_test PRIVATE src)
        target_link_libraries(neura_concurrent_heap_test PRIVATE Threads::Threads)
        neura_target_defaults(neura_concurrent_heap_test)
        add_test(NAME backend-concurrent-heap COMMAND neura_concurrent_heap_test)
        add_executable(neura_gc_warm tests/backend/concurrent-gc/warm.cpp)
        target_link_libraries(neura_gc_warm PRIVATE neura_nvm)
        neura_target_defaults(neura_gc_warm)
        add_test(NAME backend-concurrent-gc COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/backend/concurrent-gc/check.py"
            "${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura-run${CMAKE_EXECUTABLE_SUFFIX}"
            "$<TARGET_FILE:neura_gc_warm>")
        set_tests_properties(backend-concurrent-gc PROPERTIES TIMEOUT 180 FIXTURES_REQUIRED stdlib)

        add_executable(neura_concurrent_edge_cards_test tests/backend/concurrent_edge_cards_test.cpp)
        target_include_directories(neura_concurrent_edge_cards_test PRIVATE src)
        target_link_libraries(neura_concurrent_edge_cards_test PRIVATE Threads::Threads)
        neura_target_defaults(neura_concurrent_edge_cards_test)
        add_test(NAME backend-concurrent-edge-cards COMMAND neura_concurrent_edge_cards_test)
        set_tests_properties(backend-concurrent-edge-cards PROPERTIES TIMEOUT 15)
        add_test(NAME backend-concurrent-object-mark COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/backend/concurrent-object-mark/check.py"
            "${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura-run${CMAKE_EXECUTABLE_SUFFIX}")
        set_tests_properties(backend-concurrent-object-mark PROPERTIES TIMEOUT 60 FIXTURES_REQUIRED stdlib)
    endif()

    add_executable(neura_gc_journal_test tests/backend/gc_journal_test.cpp)
    target_include_directories(neura_gc_journal_test PRIVATE src)
    target_link_libraries(neura_gc_journal_test PRIVATE Threads::Threads)
    neura_target_defaults(neura_gc_journal_test)
    add_test(NAME backend-gc-journal COMMAND neura_gc_journal_test)
    add_test(NAME backend-gc-journal-run COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/backend/gc-journal/check.py"
        "${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
        "${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura-run${CMAKE_EXECUTABLE_SUFFIX}")

    set_tests_properties(backend-gc-journal-run PROPERTIES FIXTURES_REQUIRED stdlib)

    add_test(NAME backend-minor-gc COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/backend/minor-gc/check.py"
        "${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
        "${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura-run${CMAKE_EXECUTABLE_SUFFIX}")
    set_tests_properties(backend-minor-gc PROPERTIES TIMEOUT 180 FIXTURES_REQUIRED stdlib)

    add_test(NAME backend-generational-gc COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/backend/generational-gc/check.py"
        "${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
        "${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura-run${CMAKE_EXECUTABLE_SUFFIX}")
    set_tests_properties(backend-generational-gc PROPERTIES TIMEOUT 600 FIXTURES_REQUIRED stdlib)

    if(NEURA_TEST_HEAP_TRACE)
        add_test(NAME backend-heap-trace COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/backend/heap-trace/check.py"
            "${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura-run${CMAKE_EXECUTABLE_SUFFIX}")
        set_tests_properties(backend-heap-trace PROPERTIES TIMEOUT 600 FIXTURES_REQUIRED stdlib)
    endif()

    add_executable(neura_backend_tests
        tests/backend/allocation_fault.cpp
        tests/backend/assembler.cpp
        tests/backend/boundary_tests.cpp
        tests/backend/circuit_tests.cpp
        tests/backend/concurrency_evidence_tests.cpp
        tests/backend/concurrency_io_tests.cpp
        tests/backend/concurrency_tests.cpp
        tests/backend/conversion_tests.cpp
    tests/backend/decompiler_tests.cpp
        tests/backend/fleet_tests.cpp
        tests/backend/fleet_benchmark.cpp
        tests/backend/fixtures.cpp
    tests/backend/float_tests.cpp
        tests/backend/format_tests.cpp
        tests/backend/container_tests.cpp
    tests/backend/generics_tests.cpp
        tests/backend/heap_executor_tests.cpp
        tests/backend/heap_tests.cpp
        tests/backend/host_tests.cpp
        tests/backend/layered_tests.cpp
        tests/backend/nir_tests.cpp
        tests/backend/placement_tests.cpp
        tests/backend/reference_tests.cpp
        tests/backend/reuse_tests.cpp
        tests/backend/tier_tests.cpp
        tests/backend/tier2_tests.cpp
        tests/backend/tier_programs_tests.cpp
        tests/backend/tier_shadow_tests.cpp
        tests/backend/tier_unset_tests.cpp
        tests/backend/tier3_float_tests.cpp
        tests/backend/tier3_kernel_tests.cpp
        tests/backend/tier3_heap_tests.cpp
        tests/backend/tier3_host_tests.cpp
        tests/backend/tier3_inline_tests.cpp
        tests/backend/tier3_ir_tests.cpp
        tests/backend/tier3_native_tests.cpp
        tests/backend/tier3_pass_tests.cpp
        tests/backend/tier3_return_tests.cpp
        tests/backend/tier3_task_tests.cpp
        $<$<PLATFORM_ID:Linux>:src/server/request_stack.cpp>
        tests/backend/vm_tests.cpp
        tests/jit/jit_tests.cpp
        tests/jit/tier3_native_tests.cpp
        tests/ir-optimization/concurrency_support.cpp
        tests/ir-optimization/main.cpp
        tests/ir-optimization/support.cpp
    )
    target_link_libraries(neura_backend_tests PRIVATE neura_compiler neura_nvm neura_decompiler neura_runner)
    if(TARGET neura_sql)
        # The SQL engine's lease checks (host.sql_*); NEURA_HAS_SQL comes with it.
        # SQLite itself for a VFS that counts temporary files.
        target_link_libraries(neura_backend_tests PRIVATE neura_sql neura_sqlite3)
    endif()
    target_include_directories(neura_backend_tests PRIVATE tests)
    neura_target_defaults(neura_backend_tests)
    if(NEURA_ENABLE_SERVER_TLS)
        target_compile_definitions(neura_backend_tests PRIVATE NEURA_NVM_TLS)
        if(WIN32)
            target_link_libraries(neura_backend_tests PRIVATE OpenSSL::SSL OpenSSL::Crypto)
        else()
            target_link_libraries(neura_backend_tests PRIVATE neura_openssl)
            # The host TLS tests generate their loopback certificates with the
            # configured openssl CLI, not whichever one PATH finds first: the
            # macOS runners' PATH has OpenSSL 1.1.1, whose req -addext adds an
            # extension the configuration already gives a second time.
            target_compile_definitions(neura_backend_tests PRIVATE
                "NEURA_TEST_OPENSSL=\"${NEURA_SERVER_TEST_OPENSSL}\"")
        endif()
    endif()

    if(NEURA_HAS_GPU)
        target_sources(neura_backend_tests PRIVATE tests/backend/gpu_tests.cpp)
        target_link_libraries(neura_backend_tests PRIVATE neura_gpu)
        target_compile_definitions(neura_backend_tests PRIVATE NEURA_HAS_GPU=1)
        add_executable(neura_gpu_cli_test tests/backend/gpu_cli_main.cpp)
        target_link_libraries(neura_gpu_cli_test PRIVATE neura_gpu)
        neura_target_defaults(neura_gpu_cli_test)
        set(gpu_cli_test_options)
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
            add_library(neura_test_vulkan_loader SHARED tests/backend/vulkan_fault_loader.cpp)
            set_target_properties(neura_test_vulkan_loader PROPERTIES
                OUTPUT_NAME vulkan SOVERSION 1
                LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/gpu-fault-loader")
            target_include_directories(neura_test_vulkan_loader PRIVATE "${NEURA_VULKAN_INCLUDE_DIR}")
            target_compile_definitions(neura_test_vulkan_loader PRIVATE VK_NO_PROTOTYPES=1)
            target_link_libraries(neura_test_vulkan_loader PRIVATE ${CMAKE_DL_LIBS})
            neura_target_defaults(neura_test_vulkan_loader)
            add_dependencies(neura_gpu_cli_test neura_test_vulkan_loader)
            target_compile_definitions(neura_gpu_cli_test PRIVATE NEURA_TEST_VULKAN_FAULTS=1)
            list(APPEND gpu_cli_test_options
                "-DFAULT_LOADER_DIR=$<TARGET_FILE_DIR:neura_test_vulkan_loader>"
                "-DBACKEND_TESTS=$<TARGET_FILE:neura_backend_tests>")
        endif()
        add_test(NAME gpu-device COMMAND neura_backend_tests gpu_device "${CMAKE_CURRENT_SOURCE_DIR}")
        add_test(NAME gpu-cli COMMAND neura_gpu_cli_test "${CMAKE_COMMAND}"
            "-DNEURA=$<TARGET_FILE:neura>"
            "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
            "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/gpu-cli-tests"
            ${gpu_cli_test_options}
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/backend/gpu-cli.cmake")
        set_tests_properties(gpu-device gpu-cli PROPERTIES SKIP_RETURN_CODE 77 LABELS gpu TIMEOUT 1800)
    endif()

    set(backend_suites circuits floats format vm heap reuse host boundary conversion generics layered fleet placement concurrency jit)
    if(WIN32)
        # tests/backend/host_tests.cpp drives the host with POSIX sockets,
        # processes and files and holds no case on Windows; see "Tests that
        # run on fewer targets" in docs/ContinuousIntegration.md.
        list(REMOVE_ITEM backend_suites host)
    endif()
    # These tests of the heap suite search for the smallest heap a program completes in and take most of the
    # suite's time, so each is an entry of its own and backend-heap runs every other test.
    set(heap_soft_window_test the_soft_window_changes_how_often_the_collector_runs_and_nothing_else)
    set(heap_semantic_limit_test semantic_heap_limit_holds_with_soft_eviction)
    set(heap_atomic_pointer_test atomic_pointer_sequences_survive_collections)
    set(backend_heap_arguments)
    foreach(entry IN ITEMS soft_window semantic_limit atomic_pointer)
        string(REPLACE "_" "-" entry_name "${entry}")
        add_test(NAME backend-heap-${entry_name} COMMAND neura_backend_tests heap
            "${CMAKE_CURRENT_SOURCE_DIR}" ${heap_${entry}_test})
        list(APPEND backend_heap_arguments "-${heap_${entry}_test}")
    endforeach()
    foreach(suite IN LISTS backend_suites)
        add_test(NAME backend-${suite}
            COMMAND neura_backend_tests ${suite} "${CMAKE_CURRENT_SOURCE_DIR}" ${backend_${suite}_arguments})
    endforeach()
    # Every command that accepts NeuraIR refuses a forged body (docs/Project.md,
    # NeuraIR and optimization); the forges come from neura_backend_tests.
    add_test(NAME nir-visibility-routes COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/nir-visibility-routes.py" "$<TARGET_FILE:neura>"
        "$<TARGET_FILE:neura_backend_tests>" "${CMAKE_CURRENT_SOURCE_DIR}")
    # A forged artifact cannot make a never-absent value nil: each forge traps
    # at its projection in both builds, at every tier, with the JIT on and off.
    add_test(NAME nir-absent-reference-forges COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/absent-reference-forges.py" "$<TARGET_FILE:neura>"
        "$<TARGET_FILE:neura_backend_tests>" "${CMAKE_CURRENT_SOURCE_DIR}")
    # Suites in parts: a long suite outgrows its time limit, and AddressSanitizer keeps the call stack of every
    # allocation until a process ends, so it outgrows the sanitizer jobs' runners too. `name` becomes the entries
    # name-1 to name-<parts>, and each test of the suite is in exactly one of them. backend-<suite>-parts checks that.
    # Without --part the program runs the suite whole.
    function(neura_divide_suite name suite parts)
        foreach(part RANGE 1 ${parts})
            add_test(NAME ${name}-${part} COMMAND neura_backend_tests ${suite}
                "${CMAKE_CURRENT_SOURCE_DIR}" --part=${part}/${parts})
            if(ARGN)
                set_tests_properties(${name}-${part} PROPERTIES ${ARGN})
            endif()
        endforeach()
    endfunction()
    function(neura_check_parts suite parts)
        set(arguments)
        foreach(part RANGE 1 ${parts})
            list(APPEND arguments --part=${part}/${parts})
        endforeach()
        string(REPLACE "_" "-" name "${suite}")
        add_test(NAME backend-${name}-parts COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/tooling/suite-parts.py" "$<TARGET_FILE:neura_backend_tests>"
            "${CMAKE_CURRENT_SOURCE_DIR}" ${suite} ${arguments})
    endfunction()
    # The sanitizer jobs raise the limit, which is the one the whole suite had: it took 5,419 s there as one
    # entry (Tier 2 run 46275845565).
    set(NEURA_BACKEND_TIER3_TEST_TIMEOUT 1500 CACHE STRING
        "Time limit in seconds of each part of the tier3 suite, before NEURA_TEST_TIMEOUT_SCALE")
    set(tier3_parts 12)
    neura_divide_suite(backend-tier3 tier3 ${tier3_parts} TIMEOUT "${NEURA_BACKEND_TIER3_TEST_TIMEOUT}")
    neura_check_parts(tier3 ${tier3_parts})
    # These two suites are far from their time limits and are divided for their memory under AddressSanitizer.
    set(nir_parts 12)
    neura_divide_suite(backend-nir nir ${nir_parts})
    neura_check_parts(nir ${nir_parts})
    set(tier_parts 4)
    neura_divide_suite(backend-tier tier ${tier_parts})
    neura_check_parts(tier ${tier_parts})
    # The sanitizer jobs raise them. Under ThreadSanitizer backend-fleet and backend-placement took 2,976 s and
    # 3,872 s of their 9,000 in Tier 2 run 46932915132; in run 47451310522 backend-fleet took 7,460 s and
    # backend-placement reached the limit, and under the address sanitizer backend-placement took 8,369 s. Both
    # had become two to three times slower in a release build (98 s to 234 s and 166 s to 538 s in Tier 1's
    # Linux job).
    set(NEURA_BACKEND_FLEET_TEST_TIMEOUT 1500 CACHE STRING
        "Time limit in seconds of the backend-fleet test, before NEURA_TEST_TIMEOUT_SCALE")
    set(NEURA_BACKEND_PLACEMENT_TEST_TIMEOUT 1500 CACHE STRING
        "Time limit in seconds of the backend-placement test, before NEURA_TEST_TIMEOUT_SCALE")
    set_tests_properties(backend-fleet PROPERTIES TIMEOUT "${NEURA_BACKEND_FLEET_TEST_TIMEOUT}")
    set_tests_properties(backend-placement PROPERTIES TIMEOUT "${NEURA_BACKEND_PLACEMENT_TEST_TIMEOUT}")
    # backend-tier compares tier 2 with tier 0 with the default native code
    # (docs/runtime/NVM.md, "Native compilation"); this runs it again with
    # every region on the region interpreter.
    neura_divide_suite(backend-tier-interpreter tier ${tier_parts} ENVIRONMENT NEURA_JIT=off)
    # Native tier 3 is the default (docs/runtime/NVM.md, "Execution tiers"), so
    # the suites above exercise function programs; these run the tier 2
    # region suites with tier 3 off, so that a plain ctest covers regions too.
    neura_divide_suite(backend-tier-off tier ${tier_parts} ENVIRONMENT NEURA_TIER3=off)
    add_test(NAME backend-jit-off COMMAND neura_backend_tests jit "${CMAKE_CURRENT_SOURCE_DIR}")
    set_tests_properties(backend-jit-off PROPERTIES ENVIRONMENT NEURA_TIER3=off)
    # Entries of programs that find a slot unset, without and with the checks of
    # NEURA_TIER3_VERIFY on what the entry analysis found.
    add_test(NAME backend-tier-unset COMMAND neura_backend_tests tier_unset "${CMAKE_CURRENT_SOURCE_DIR}")
    add_test(NAME backend-tier-unset-verify COMMAND neura_backend_tests tier_unset "${CMAKE_CURRENT_SOURCE_DIR}")
    set_tests_properties(backend-tier-unset backend-tier-unset-verify PROPERTIES TIMEOUT 300)
    set_tests_properties(backend-tier-unset-verify PROPERTIES ENVIRONMENT NEURA_TIER3_VERIFY=1)
    # Tier 3's checkable variant under the region check of NEURA_TIER_CHECK=1.
    add_test(NAME backend-tier3-check COMMAND neura_backend_tests tier3_check "${CMAKE_CURRENT_SOURCE_DIR}")
    set_tests_properties(backend-tier3-check PROPERTIES ENVIRONMENT "NEURA_TIER_CHECK=1;NEURA_TIER3=interp")
    # Native programs beside a task scheduler (docs/runtime/NVM.md, "Tier 3 with tasks").
    # Two parts, because ThreadSanitizer brings the whole suite near the time limit.
    neura_divide_suite(backend-tier3-tasks tier3_tasks 2 TIMEOUT 900)
    neura_check_parts(tier3_tasks 2)
    add_test(NAME backend-tier2-portable-fallback COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/backend/check-tier2-fallback.py" "$<TARGET_FILE:neura>")
    set_tests_properties(backend-tier2-portable-fallback PROPERTIES TIMEOUT 120)
    # These fixtures require x86-64 native Tier 3.
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND neura_host_arch STREQUAL "x86_64")
        # The poll count at a frame limit shows only beside the shadow of NEURA_TIER_CHECK=2.
        add_test(NAME backend-tier3-tasks-shadow COMMAND neura_backend_tests tier3_tasks "${CMAKE_CURRENT_SOURCE_DIR}"
            tasks_in_native_code_charge_every_frame_at_every_heap_and_frame_limit)
        # A run that stops at its request's deadline is not the shadow's to stop.
        add_test(NAME backend-tier3-tasks-shadow-deadline COMMAND neura_backend_tests tier3_tasks "${CMAKE_CURRENT_SOURCE_DIR}"
            tasks_in_native_code_read_the_request_clock_at_the_steps_of_tier_0)
        set_tests_properties(backend-tier3-tasks-shadow backend-tier3-tasks-shadow-deadline PROPERTIES
            TIMEOUT 300 ENVIRONMENT NEURA_TIER_CHECK=2)
        add_test(NAME backend-tier3-native-profile COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/backend/tier3/native-profile.py"
            "$<TARGET_FILE:neura>" "$<TARGET_FILE:neura-run>")
        set_tests_properties(backend-tier3-native-profile PROPERTIES TIMEOUT 120)
        add_test(NAME backend-tier3-nil-result COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/bench-wall/check-tier-invariant.py"
            --candidate "$<TARGET_FILE:neura>" --fixture nil-result)
        set_tests_properties(backend-tier3-nil-result PROPERTIES TIMEOUT 180)
        add_test(NAME backend-tier3-preflight-backoff COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/backend/tier3/preheader-backoff.py" "$<TARGET_FILE:neura>"
            "$<TARGET_FILE:neura_backend_tests>" "${CMAKE_CURRENT_SOURCE_DIR}")
        set_tests_properties(backend-tier3-preflight-backoff PROPERTIES TIMEOUT 120)
        add_test(NAME backend-tier3-osr-preheader COMMAND neura_backend_tests tier3_osr
            "${CMAKE_CURRENT_SOURCE_DIR}" specialised_heap_preheaders_replay_and_back_off)
        set_tests_properties(backend-tier3-osr-preheader PROPERTIES TIMEOUT 120)
        # The whole group: the nests of loops entered at an inner one as well.
        add_test(NAME backend-tier3-nests COMMAND neura_backend_tests tier3_osr "${CMAKE_CURRENT_SOURCE_DIR}")
        set_tests_properties(backend-tier3-nests PROPERTIES TIMEOUT 300 ENVIRONMENT NEURA_TIER3_VERIFY=1)
        # The flag check of NEURA_TIER3_VERIFY aborts: each case is a child process.
        add_test(NAME backend-tier3-flag-facts COMMAND neura_backend_tests tier3_flag_facts
            "${CMAKE_CURRENT_SOURCE_DIR}")
        set_tests_properties(backend-tier3-flag-facts PROPERTIES TIMEOUT 120 ENVIRONMENT NEURA_TIER3_VERIFY=1)
        # Under the check a fast operation's helper leaves no vector register as it was.
        add_test(NAME backend-tier3-float-text COMMAND neura_backend_tests tier3
            "${CMAKE_CURRENT_SOURCE_DIR}" the_text_of_a_floats_bits_is_read_from_its_vector_register)
        set_tests_properties(backend-tier3-float-text PROPERTIES TIMEOUT 120 ENVIRONMENT NEURA_TIER3_VERIFY=1)
        add_test(NAME backend-tier3-refused-entry COMMAND neura_backend_tests tier3
            "${CMAKE_CURRENT_SOURCE_DIR}" a_refused_function_entry_leaves_the_specializations_as_they_are)
        set_tests_properties(backend-tier3-refused-entry PROPERTIES TIMEOUT 120 ENVIRONMENT NEURA_TIER3_VERIFY=1)
        # Under the check the bits that a kernel leaves open above its result are set.
        foreach(part RANGE 1 6)
            add_test(NAME backend-tier3-kernel-results-${part} COMMAND neura_backend_tests tier3
                "${CMAKE_CURRENT_SOURCE_DIR}" kernels_give_what_their_helper_does_part_${part})
            set_tests_properties(backend-tier3-kernel-results-${part} PROPERTIES TIMEOUT 240 ENVIRONMENT NEURA_TIER3_VERIFY=1)
        endforeach()
        # Without native frames a return to native code pops its frame in
        # place. Native frames hide some errors of that pop, so two of the
        # return tests run again without them.
        add_test(NAME backend-tier3-return-frame-stack COMMAND neura_backend_tests tier3
            "${CMAKE_CURRENT_SOURCE_DIR}" a_result_returned_through_a_written_frame_is_the_callers_values)
        add_test(NAME backend-tier3-return-frame-stack-words COMMAND neura_backend_tests tier3
            "${CMAKE_CURRENT_SOURCE_DIR}" a_result_of_several_words_returns_in_native_code)
        set_tests_properties(backend-tier3-return-frame-stack backend-tier3-return-frame-stack-words PROPERTIES
            TIMEOUT 300 ENVIRONMENT NEURA_TIER3_NATIVE_FRAMES=0)
        add_test(NAME backend-tier3-guarded-preheader COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/backend/tier3/guarded-preheader.py" "$<TARGET_FILE:neura>")
        set_tests_properties(backend-tier3-guarded-preheader PROPERTIES TIMEOUT 300)
        add_test(NAME backend-tier3-hash-walk COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/backend/tier3/hash-walk.py" "$<TARGET_FILE:neura>")
        set_tests_properties(backend-tier3-hash-walk PROPERTIES TIMEOUT 300)
        set(neura_path_check)
        if(NOT NEURA_TEST_FRAME_HOOKS)
            set(neura_path_check "$<$<CONFIG:Release,RelWithDebInfo,MinSizeRel>:--check-paths>")
        endif()
        add_test(NAME backend-tier3-fast-paths COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/backend/tier3/fast-paths.py" "$<TARGET_FILE:neura>"
            ${neura_path_check})
        set_tests_properties(backend-tier3-fast-paths PROPERTIES TIMEOUT 300)
        add_test(NAME backend-tier3-byte-loops COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/backend/tier3/fast-paths.py" "$<TARGET_FILE:neura>"
            --byte-loops ${neura_path_check})
        set_tests_properties(backend-tier3-byte-loops PROPERTIES TIMEOUT 300)
        add_test(NAME backend-tier3-allocation-paths COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/backend/tier3/fast-paths.py" "$<TARGET_FILE:neura>"
            --allocations ${neura_path_check})
        set_tests_properties(backend-tier3-allocation-paths PROPERTIES TIMEOUT 300)
        add_test(NAME backend-tier3-append-paths COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/backend/tier3/fast-paths.py" "$<TARGET_FILE:neura>"
            --appends ${neura_path_check})
        set_tests_properties(backend-tier3-append-paths PROPERTIES TIMEOUT 300)
        add_test(NAME backend-tier3-construction-paths COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/backend/tier3/fast-paths.py" "$<TARGET_FILE:neura>"
            --constructions ${neura_path_check})
        set_tests_properties(backend-tier3-construction-paths PROPERTIES TIMEOUT 300)
        add_test(NAME backend-tier3-region-paths COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/backend/tier3/fast-paths.py" "$<TARGET_FILE:neura>"
            --regions ${neura_path_check})
        set_tests_properties(backend-tier3-region-paths PROPERTIES TIMEOUT 300)
        add_test(NAME backend-tier3-sums COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/backend/tier3/fast-paths.py" "$<TARGET_FILE:neura>"
            --sums ${neura_path_check})
        set_tests_properties(backend-tier3-sums PROPERTIES TIMEOUT 300)
        add_test(NAME backend-tier3-overflowing-sums COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/backend/tier3/fast-paths.py" "$<TARGET_FILE:neura>"
            --overflowing-sums ${neura_path_check})
        set_tests_properties(backend-tier3-overflowing-sums PROPERTIES TIMEOUT 300)
        add_test(NAME backend-tier3-subscripts COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/backend/tier3/fast-paths.py" "$<TARGET_FILE:neura>"
            --subscripts ${neura_path_check})
        set_tests_properties(backend-tier3-subscripts PROPERTIES TIMEOUT 300)
        add_test(NAME backend-tier3-removed-elements COMMAND neura_backend_tests tier3_removals
            "${CMAKE_CURRENT_SOURCE_DIR}")
        set_tests_properties(backend-tier3-removed-elements PROPERTIES TIMEOUT 300)
        add_test(NAME backend-tier3-removals COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/backend/tier3/removals.py" "$<TARGET_FILE:neura>")
        set_tests_properties(backend-tier3-removals PROPERTIES TIMEOUT 300)
        if(NEURA_TEST_FRAME_HOOKS)
            add_test(NAME backend-tier3-sparse-verify COMMAND neura_backend_tests tier3_sparse
                "${CMAKE_CURRENT_SOURCE_DIR}")
            set_tests_properties(backend-tier3-sparse-verify PROPERTIES TIMEOUT 120
                ENVIRONMENT "NEURA_TIER3_VERIFY=1;NEURA_TIER3_TEST_SPARSE_FRAMES=1")
            add_test(NAME backend-tier3-kept-checks COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/backend/tier3/kept-checks.py" "$<TARGET_FILE:neura>")
            set_tests_properties(backend-tier3-kept-checks PROPERTIES TIMEOUT 600)
            # What a sparse frame leaves out is overwritten around every host
            # request: a reader the liveness does not know changes the run.
            add_test(NAME backend-tier3-poisoned-requests COMMAND neura_backend_tests tier3
                "${CMAKE_CURRENT_SOURCE_DIR}" a_request_needs_only_the_slots_its_ways_on_read)
            add_test(NAME backend-tier3-poisoned-callbacks COMMAND neura_backend_tests tier3
                "${CMAKE_CURRENT_SOURCE_DIR}" a_callback_runs_over_frames_that_wait_at_a_request)
            set_tests_properties(backend-tier3-poisoned-requests backend-tier3-poisoned-callbacks PROPERTIES
                TIMEOUT 120 ENVIRONMENT NEURA_TIER3_TEST_POISON_REQUESTS=1)
            # Plain code, with every vector register overwritten after a fast operation's helper.
            add_test(NAME backend-tier3-waiting-registers COMMAND neura_backend_tests tier3_waiting
                "${CMAKE_CURRENT_SOURCE_DIR}")
            set_tests_properties(backend-tier3-waiting-registers PROPERTIES TIMEOUT 300
                ENVIRONMENT NEURA_TIER3_TEST_WAITING=1)
            # With assertions enabled, Tier 3 verification requires full frames.
            get_property(neura_multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
            string(TOLOWER "${CMAKE_BUILD_TYPE}" neura_frame_build_type)
            if(neura_multi_config OR neura_frame_build_type MATCHES "^(release|relwithdebinfo|minsizerel)$")
                set(neura_frame_test_configs)
                if(neura_multi_config)
                    set(neura_frame_test_configs CONFIGURATIONS Release RelWithDebInfo MinSizeRel)
                endif()
                add_test(NAME backend-tier3-frame-recovery COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/bench-wall/check-frame-recovery.py"
                    --candidate "$<TARGET_FILE:neura>" --fixture --seed 277
                    --out-dir "${CMAKE_CURRENT_BINARY_DIR}/backend-tier3-frame-recovery"
                    ${neura_frame_test_configs})
                set_tests_properties(backend-tier3-frame-recovery PROPERTIES TIMEOUT 180
                    FIXTURES_REQUIRED neura_frame_recovery)
                # The script refuses an output directory that exists, so that it never writes over the logs of
                # another run. An earlier run of this entry has left one.
                add_test(NAME backend-tier3-frame-recovery-clean COMMAND "${CMAKE_COMMAND}" -E rm -rf
                    "${CMAKE_CURRENT_BINARY_DIR}/backend-tier3-frame-recovery"
                    ${neura_frame_test_configs})
                set_tests_properties(backend-tier3-frame-recovery-clean PROPERTIES
                    FIXTURES_SETUP neura_frame_recovery)
            endif()
        endif()
    endif()

    add_test(NAME backend-each COMMAND "${CMAKE_COMMAND}"
        "-DNEURA=$<TARGET_FILE:neura>"
        "-DNEURA_HAS_GPU=${NEURA_HAS_GPU}"
        "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
        "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/backend-each-tests"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/backend/each.cmake"
    )

    foreach(feature IN ITEMS raw mptcp udp-coalescing seqpacket ebpf)
        set(socket_feature_arguments)
        if(feature STREQUAL "raw" AND NOT WIN32)
            list(APPEND socket_feature_arguments --backend-tests "$<TARGET_FILE:neura_backend_tests>")
        endif()
        add_test(NAME stdlib-net-socket-${feature} COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/stdlib/net-socket/loopback/optional.py"
            --neura "$<TARGET_FILE:neura>" --feature "${feature}" ${socket_feature_arguments})
        # Without the platform precondition the driver checks the documented refusal instead of skipping.
        set_tests_properties(stdlib-net-socket-${feature} PROPERTIES TIMEOUT 120)
    endforeach()
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NEURA_ENABLE_SERVER_TLS)
        add_executable(neura_tls_resolver_deadline_tests tests/backend/tls_resolver_deadline_tests.cpp)
        target_link_libraries(neura_tls_resolver_deadline_tests PRIVATE neura_nvm neura_openssl)
        target_link_options(neura_tls_resolver_deadline_tests PRIVATE -Wl,--wrap=getaddrinfo
            -Wl,--wrap=pthread_create -Wl,--wrap=pthread_cond_clockwait -Wl,--wrap=_ZNSt6chrono3_V212steady_clock3nowEv)
        neura_target_defaults(neura_tls_resolver_deadline_tests)
        add_test(NAME tls-resolver-deadline COMMAND neura_tls_resolver_deadline_tests)
        set_tests_properties(tls-resolver-deadline PROPERTIES TIMEOUT 10)
        add_test(NAME stdlib-net-tls-ktls COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/stdlib/net-tls/ktls.py" "$<TARGET_FILE:neura_backend_tests>"
            "${CMAKE_CURRENT_SOURCE_DIR}" "${NEURA_SERVER_TEST_OPENSSL}")
        set_tests_properties(stdlib-net-tls-ktls PROPERTIES TIMEOUT 45)
    endif()

    # Standard library tests under the reference evaluator and NVM.
    set(NEURA_REFERENCE_TEST_TIMEOUT 3600 CACHE STRING
        "CTest limit, in seconds, for each backend reference library shard")
    add_test(NAME backend-reference-overloads COMMAND neura_backend_tests reference
        "${CMAKE_CURRENT_SOURCE_DIR}" overloads_match_the_evaluator)
    add_test(NAME backend-reference-primitive COMMAND neura_backend_tests reference
        "${CMAKE_CURRENT_SOURCE_DIR}" primitive_references_match_the_evaluator)
    set(reference_shards 5)
    foreach(shard RANGE 1 ${reference_shards})
        add_test(NAME backend-reference-library-${shard} COMMAND neura_backend_tests reference
            "${CMAKE_CURRENT_SOURCE_DIR}" library_tests_match_the_evaluator)
        # The original suite's scheduling weight was 2640 seconds.
        set_tests_properties(backend-reference-library-${shard} PROPERTIES
            ENVIRONMENT "NEURA_REFERENCE_SHARD=${shard}/${reference_shards}"
            TIMEOUT "${NEURA_REFERENCE_TEST_TIMEOUT}" COST 528
            PROCESSORS 4) # It compares up to four files at a time.
    endforeach()

    foreach(suite IN ITEMS lossless lift)
        add_test(NAME decompiler-${suite}
            COMMAND neura_backend_tests ${suite} "${CMAKE_CURRENT_SOURCE_DIR}")
    endforeach()
    # Keep the behavior cases independent. Each uses the former suite's
    # timeout, with the sanitizer workflow's longer limit where configured.
    set(NEURA_DECOMPILER_BEHAVIOR_TEST_TIMEOUT 3600 CACHE STRING
        "CTest limit, in seconds, for each decompiler behavior test")
    add_test(NAME decompiler-behavior-trace-replay COMMAND neura_backend_tests behavior
        "${CMAKE_CURRENT_SOURCE_DIR}" resynthesized_images_replay_the_original_trace)
    add_test(NAME decompiler-behavior-scalar-equivalence COMMAND neura_backend_tests behavior
        "${CMAKE_CURRENT_SOURCE_DIR}" resynthesized_functions_agree_exhaustively)
    set_tests_properties(decompiler-behavior-trace-replay decompiler-behavior-scalar-equivalence
        PROPERTIES TIMEOUT "${NEURA_DECOMPILER_BEHAVIOR_TEST_TIMEOUT}")

    # Lifted blocks (src/lift): the structural and overflow proofs, and the
    # lowered blocks against the reference evaluator over a program corpus.
    add_executable(neura_lift_tests
        tests/lift/lift_tests.cpp
        tests/ir-optimization/main.cpp
        tests/ir-optimization/support.cpp
    )
    target_link_libraries(neura_lift_tests PRIVATE neura_lift neura_compiler neura_nvm)
    target_include_directories(neura_lift_tests PRIVATE tests)
    neura_target_defaults(neura_lift_tests)
    foreach(suite IN ITEMS proof overflow execute corpus floats)
        add_test(NAME lift-${suite} COMMAND neura_lift_tests ${suite} "${CMAKE_CURRENT_SOURCE_DIR}")
    endforeach()
    # Graphs and proofs that do not depend on the C++ compiler (tests/lift/portable.cmake).
    add_test(NAME lift-portable COMMAND ${CMAKE_COMMAND}
        "-DNEURA=$<TARGET_FILE:neura>"
        "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
        "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/lift-portable"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/lift/portable.cmake")

    # What a change to the shared runtime sources breaks in the browser's runtime, without the Emscripten SDK: the
    # C++ sources of that target, compiled here with its definitions and checked for errors only. The real build is
    # the browser runtime job's (docs/ContinuousIntegration.md).
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_CXX_COMPILER_ID MATCHES "^(GNU|Clang)$")
        add_test(NAME wasm-runtime-compiles COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/wasm/check-compiles.py" --compiler "${CMAKE_CXX_COMPILER}"
            --include "$<TARGET_PROPERTY:neura_lift,INCLUDE_DIRECTORIES>"
            --source-dir "${CMAKE_CURRENT_SOURCE_DIR}" ${neura_wasm_nvm_sources}
            $<TARGET_PROPERTY:neura_nvr,SOURCES> $<TARGET_PROPERTY:neura_lift,SOURCES>
            $<TARGET_PROPERTY:neura_circuit,SOURCES>
            COMMAND_EXPAND_LISTS)
        set_tests_properties(wasm-runtime-compiles PROPERTIES TIMEOUT 600 PROCESSORS 2)
    endif()

    add_test(NAME backend-cli COMMAND ${CMAKE_COMMAND}
        "-DNEURA=$<TARGET_FILE:neura>"
        "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
        "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/backend-tests"
        "-DTLS_ENABLED=${NEURA_ENABLE_SERVER_TLS}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/backend/cli.cmake"
    )

    add_test(NAME backend-peak-bound COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/backend/peak-bound.py" "$<TARGET_FILE:neura>")
    set_tests_properties(backend-peak-bound PROPERTIES TIMEOUT 600)

    add_test(NAME backend-stdlib COMMAND ${CMAKE_COMMAND}
        "-DNEURA=$<TARGET_FILE:neura>"
        "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/backend-stdlib-tests"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/backend/stdlib.cmake"
    )

    # Std.Encoding.Internal.Deflate against Python's zlib (tests/backend/deflate.cmake).
    add_test(NAME backend-encoding-deflate-internal COMMAND ${CMAKE_COMMAND}
        "-DNEURA=$<TARGET_FILE:neura>"
        "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
        "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/backend-deflate-tests"
        "-DPYTHON=${Python3_EXECUTABLE}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/backend/deflate.cmake"
    )

    # Std.Net.Http.Internal.Huffman and Hpack against RFC 7541 and nghttp2 (tests/backend/hpack.cmake).
    add_test(NAME backend-http-hpack-internal COMMAND ${CMAKE_COMMAND}
        "-DNEURA=$<TARGET_FILE:neura>"
        "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
        "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/backend-hpack-tests"
        "-DPYTHON=${Python3_EXECUTABLE}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/backend/hpack.cmake"
    )

    add_test(NAME backend-install COMMAND ${CMAKE_COMMAND}
        "-DBINARY_DIR=${CMAKE_CURRENT_BINARY_DIR}"
        "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
        "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/install-tests"
        "-DCONFIG=$<CONFIG>"
        # Script mode has no CMAKE_EXECUTABLE_SUFFIX of its own (neura.exe on Windows).
        "-DCMAKE_EXECUTABLE_SUFFIX=${CMAKE_EXECUTABLE_SUFFIX}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/backend/install.cmake"
    )

    # A small C library for the foreign-interop tests, built as a shared
    # library for Std.DynamicForeign and as a position-independent static
    # archive for C imports.
    enable_language(C)
    foreach(kind IN ITEMS SHARED STATIC)
        string(TOLOWER "${kind}" suffix)
        add_library(neura_test_mathops_${suffix} ${kind} tests/native/mathops.c)
        set_target_properties(neura_test_mathops_${suffix} PROPERTIES
            OUTPUT_NAME mathops
            POSITION_INDEPENDENT_CODE ON
            LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/native-tests"
            ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/native-tests"
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/native-tests")
    endforeach()
    # The tests name the shared library libmathops.so. dlopen ignores a file's
    # suffix, so on macOS the Mach-O dynamic library keeps that name instead of
    # CMake's libmathops.dylib.
    set_target_properties(neura_test_mathops_shared PROPERTIES SUFFIX ".so")
    if(WIN32)
        # The same names on Windows, which the tests and their '// args:'
        # lines use: libmathops.so is the DLL, which exports every function of
        # mathops.c, and libmathops.a the static COFF archive. The DLL's
        # import library takes another name, mathops-import.lib.
        set_target_properties(neura_test_mathops_shared PROPERTIES
            PREFIX "lib"
            WINDOWS_EXPORT_ALL_SYMBOLS ON
            ARCHIVE_OUTPUT_NAME mathops-import)
        # The generated C-import shim uses the release static CRT in every
        # SDK build. The static fixture must use the same runtime in Debug.
        set_target_properties(neura_test_mathops_static PROPERTIES PREFIX "lib" SUFFIX ".a"
            MSVC_RUNTIME_LIBRARY MultiThreaded)
    endif()
    set(neura_native_test_dir "${CMAKE_CURRENT_BINARY_DIR}/native-tests")
    add_test(NAME backend-capabilities COMMAND ${CMAKE_COMMAND}
        "-DNEURA=$<TARGET_FILE:neura>"
        "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
        "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/backend-capabilities-tests"
        "-DMATHOPS=$<TARGET_FILE:neura_test_mathops_shared>"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/backend/capabilities.cmake")
    if(TARGET neura_launcher AND NOT WIN32)
        add_test(NAME native-policy COMMAND ${CMAKE_COMMAND}
            "-DNEURA=$<TARGET_FILE:neura>"
            "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
            "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/native-executable-policy"
            "-DMATHOPS=$<TARGET_FILE:neura_test_mathops_shared>"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/native/policy.cmake")
        add_test(NAME native-install COMMAND ${CMAKE_COMMAND}
            "-DBINARY_DIR=${CMAKE_CURRENT_BINARY_DIR}"
            "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
            "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/native-executable-install"
            "-DCONFIG=$<CONFIG>" "-DTRIPLE=${neura_launcher_triple}"
            "-DHAS_STATIC=${NEURA_HAS_STATIC_LAUNCHER}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/native/install-executable.cmake")
        add_test(NAME native-c-import COMMAND ${CMAKE_COMMAND}
            "-DNEURA=$<TARGET_FILE:neura>"
            "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
            "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/native-executable-c-import"
            "-DMATHOPS=$<TARGET_FILE:neura_test_mathops_static>" "-DTRIPLE=${neura_launcher_triple}"
            "-DHAS_STATIC=${NEURA_HAS_STATIC_LAUNCHER}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/native/c-import-executable.cmake")
    elseif(TARGET neura_launcher)
        # The PE launcher's tests (cmake/windows/launchers.cmake).
        neura_windows_hook(launcher_tests)
    else()
        message(STATUS "No Neura launcher for ${CMAKE_SYSTEM_NAME}: native executable tests are not registered "
            "(native-build, native-run, native-container, native-policy, native-install, native-c-import); "
            "native-replay skips its launcher comparisons")
    endif()

    # The standard library: one fixture installs the tool and the library
    # into a fresh prefix, and each area of tests/stdlib runs against that
    # installation (tests/stdlib/area.cmake describes the layout).
    add_test(NAME stdlib-install COMMAND ${CMAKE_COMMAND}
        "-DBINARY_DIR=${CMAKE_CURRENT_BINARY_DIR}"
        "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
        "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install"
        "-DCONFIG=$<CONFIG>"
        # Script mode has no CMAKE_EXECUTABLE_SUFFIX of its own (neura.exe on Windows).
        "-DCMAKE_EXECUTABLE_SUFFIX=${CMAKE_EXECUTABLE_SUFFIX}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/stdlib/install.cmake"
    )
    set_tests_properties(stdlib-install PROPERTIES FIXTURES_SETUP stdlib)
    set(native_fetch_options --without-tls)
    if(NEURA_ENABLE_SERVER_TLS)
        set(native_fetch_options --openssl "${NEURA_SERVER_TEST_OPENSSL}")
        if(TARGET neura_nghttp2 AND TARGET neura-server-host)
            list(APPEND native_fetch_options --http2 --host "$<TARGET_FILE:neura-server-host>")
        endif()
    endif()
    add_test(NAME stdlib-net-http-native-fetch COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/stdlib/net-http/native-fetch.py"
        --neura "$<TARGET_FILE:neura>" ${native_fetch_options})
    set_tests_properties(stdlib-net-http-native-fetch PROPERTIES TIMEOUT 300)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_executable(neura_client_resolver_tests tests/host-standalone/client-resolver.cpp)
        target_link_libraries(neura_client_resolver_tests PRIVATE neura_nvm)
        target_link_options(neura_client_resolver_tests PRIVATE -Wl,--wrap=getaddrinfo -Wl,--wrap=pthread_create)
        neura_target_defaults(neura_client_resolver_tests)
        add_test(NAME client-resolver COMMAND neura_client_resolver_tests)
        set_tests_properties(client-resolver PROPERTIES TIMEOUT 10)
        # Focused socket provider regressions. A missing OS feature exits 77.
        foreach(standalone IN ITEMS socket-transfers zerocopy-readiness mdns-admission)
            string(REPLACE "-" "_" standalone_target "neura_${standalone}_tests")
            add_executable(${standalone_target} tests/host-standalone/${standalone}.cpp)
            target_link_libraries(${standalone_target} PRIVATE neura_nvm)
            neura_target_defaults(${standalone_target})
            add_test(NAME host-${standalone} COMMAND ${standalone_target})
            set_tests_properties(host-${standalone} PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77)
        endforeach()
        # Simulates a zero-copy completion backlog in front of a real notice.
        target_link_options(neura_zerocopy_readiness_tests PRIVATE -Wl,--wrap=recvmsg)
        add_executable(neura_http_fetch_origin_tests tests/host-standalone/http-fetch-origins.cpp)
        target_link_libraries(neura_http_fetch_origin_tests PRIVATE neura_nvm)
        target_link_options(neura_http_fetch_origin_tests PRIVATE
            -Wl,--wrap=getaddrinfo -Wl,--wrap=socket -Wl,--wrap=connect)
        neura_target_defaults(neura_http_fetch_origin_tests)
        add_test(NAME http-fetch-origins COMMAND neura_http_fetch_origin_tests)
        set_tests_properties(http-fetch-origins PROPERTIES TIMEOUT 20)
        add_executable(neura_http_fetch_run_tests tests/host-standalone/http-fetch-runs.cpp)
        target_link_libraries(neura_http_fetch_run_tests PRIVATE neura_nvm)
        neura_target_defaults(neura_http_fetch_run_tests)
        # Holds exchanges before they close their sockets and at an allocation, and takes the time limit from
        # their waits.
        target_link_options(neura_http_fetch_run_tests PRIVATE -Wl,--wrap=close -Wl,--wrap=poll
            -Wl,--wrap=pthread_cond_clockwait -Wl,--wrap=getaddrinfo -Wl,--wrap=recv -Wl,--wrap=shutdown
            -Wl,--wrap=__recv_chk -Wl,--wrap=__poll_chk -Wl,--wrap=_Znwm)
        if(NEURA_ENABLE_SERVER_TLS)
            # The test holds an exchange before it reads the CA certificates, and counts the reads.
            target_compile_definitions(neura_http_fetch_run_tests PRIVATE NEURA_TEST_TLS)
            target_link_libraries(neura_http_fetch_run_tests PRIVATE neura_openssl)
            target_link_options(neura_http_fetch_run_tests PRIVATE
                -Wl,--wrap=SSL_CTX_new -Wl,--wrap=SSL_CTX_set_default_verify_paths)
        endif()
        add_test(NAME http-fetch-runs COMMAND neura_http_fetch_run_tests)
        set_tests_properties(http-fetch-runs PROPERTIES TIMEOUT 120)
    endif()
    # Windows qualification of secret memory and the VM generation counter. It is registered on Windows
    # only: Tier 1 fails on a skipped test.
    if(WIN32)
        add_executable(neura_windows_secret_memory_tests tests/host-standalone/windows-secret-memory.cpp)
        target_link_libraries(neura_windows_secret_memory_tests PRIVATE neura_nvm)
        neura_target_defaults(neura_windows_secret_memory_tests)
        add_test(NAME host-windows-secret-memory COMMAND neura_windows_secret_memory_tests)
        set_tests_properties(host-windows-secret-memory PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77)
    endif()
    add_executable(neura_hpack_codec_tests tests/host-standalone/hpack-codec.cpp)
    target_link_libraries(neura_hpack_codec_tests PRIVATE neura_nvm)
    if(TARGET neura_nghttp2)
        target_compile_definitions(neura_hpack_codec_tests PRIVATE NEURA_NVM_HTTP2)
    endif()
    neura_target_defaults(neura_hpack_codec_tests)
    add_test(NAME hpack-codec COMMAND neura_hpack_codec_tests)
    if(NEURA_ENABLE_SERVER_TLS)
        add_executable(neura_tls_material_test tests/host-standalone/tls-material.cpp)
        target_link_libraries(neura_tls_material_test PRIVATE neura_nvm)
        if(WIN32)
            target_link_libraries(neura_tls_material_test PRIVATE OpenSSL::SSL OpenSSL::Crypto)
        else()
            target_link_libraries(neura_tls_material_test PRIVATE neura_openssl)
        endif()
        neura_target_defaults(neura_tls_material_test)
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
            target_link_options(neura_tls_material_test PRIVATE "LINKER:--wrap=open" "LINKER:--wrap=openat")
        endif()
        add_test(NAME tls-material COMMAND neura_tls_material_test)
        set(h2_loopback_options)
        if(TARGET neura_nghttp2)
            list(APPEND h2_loopback_options --hpack)
        endif()
        set(NEURA_TEST_RELEASE_COMPILER "" CACHE FILEPATH
            "In a sanitizer build, a neura from a Release build of the same sources that compiles the programs of stdlib-net-http-h2-loopback; empty uses this build's own")
        if(NEURA_TEST_RELEASE_COMPILER)
            if(NOT CMAKE_CXX_FLAGS MATCHES "-fsanitize=")
                message(FATAL_ERROR "NEURA_TEST_RELEASE_COMPILER is for a sanitizer build only")
            endif()
            list(APPEND h2_loopback_options --compiler "${NEURA_TEST_RELEASE_COMPILER}")
        endif()
        add_test(NAME stdlib-net-http-h2-loopback COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/stdlib/net-http-proto/h2-loopback.py"
            --neura "$<TARGET_FILE:neura>" --openssl "${NEURA_SERVER_TEST_OPENSSL}" ${h2_loopback_options})
        set_tests_properties(stdlib-net-http-h2-loopback PROPERTIES TIMEOUT 180)
        add_test(NAME stdlib-net-tls-loopback COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/stdlib/net-tls/loopback.py"
            --neura "$<TARGET_FILE:neura>" --openssl "${NEURA_SERVER_TEST_OPENSSL}")
        # Revocation by CRLs in the trust bundle (TLS and QUIC, both sides), the TLS 1.2 suite list and the
        # refused renegotiation.
        add_test(NAME stdlib-net-tls-policy COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/stdlib/net-tls/policy.py"
            --neura "$<TARGET_FILE:neura>" --openssl "${NEURA_SERVER_TEST_OPENSSL}")
        set_tests_properties(stdlib-net-tls-policy PROPERTIES TIMEOUT 180)
        # The DTLS 1.3 client that requests a key update in the key-update cases, over the pinned OpenSSL
        # library (OpenSSL's s_client takes the update as a typed command, which a pipe cannot give it on
        # Windows).
        add_executable(neura_dtls_key_update_peer tests/host-standalone/dtls-key-update-peer.cpp)
        target_link_libraries(neura_dtls_key_update_peer PRIVATE neura_openssl)
        neura_target_defaults(neura_dtls_key_update_peer)
        add_test(NAME stdlib-net-dtls-loopback COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/stdlib/net-tls/dtls-loopback.py"
            --neura "$<TARGET_FILE:neura>" --openssl "${NEURA_SERVER_TEST_OPENSSL}"
            --key-update-peer "$<TARGET_FILE:neura_dtls_key_update_peer>")
        set_tests_properties(stdlib-net-dtls-loopback PROPERTIES TIMEOUT 180)
        # QUIC handles shared between tasks: the provider
        # through the driver, then a program recorded and replayed.
        add_executable(neura_quic_provider_tests tests/host-standalone/quic-provider.cpp)
        # neura_openssl: the test's own silent QUIC clients.
        target_link_libraries(neura_quic_provider_tests PRIVATE neura_nvm neura_openssl)
        neura_target_defaults(neura_quic_provider_tests)
        add_test(NAME host-quic-provider COMMAND neura_quic_provider_tests "${NEURA_SERVER_TEST_OPENSSL}")
        set_tests_properties(host-quic-provider PROPERTIES TIMEOUT 120)
        add_test(NAME stdlib-net-quic-loopback COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/stdlib/net-quic/quic-loopback.py"
            --neura "$<TARGET_FILE:neura>" --openssl "${NEURA_SERVER_TEST_OPENSSL}")
        set_tests_properties(stdlib-net-quic-loopback PROPERTIES TIMEOUT 180)
        # DoqTransport on the general QUIC provider against a Neura responder.
        # Every case passes its CA bundle explicitly, so it runs on Windows too;
        # only its system-trust case, which SSL_CERT_FILE sets, is POSIX only.
        add_test(NAME stdlib-net-dns-doq-loopback COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/stdlib/net-dns/doq/doq-loopback.py"
            --neura "$<TARGET_FILE:neura>" --openssl "${NEURA_SERVER_TEST_OPENSSL}")
        set_tests_properties(stdlib-net-dns-doq-loopback PROPERTIES TIMEOUT 400)
        # Whole-call gRPC deadlines against raw HTTP/2 peers that stop granting window, stall, trickle, or stop
        # reading the socket, over h2c and TLS, at tier 0 and tier 2, live and replayed. Not on Windows: how its
        # socket buffers fill under a peer that stops reading is not yet checked there.
        if(NOT WIN32)
            add_test(NAME stdlib-net-rpc-deadline COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/stdlib/net-rpc/deadline/deadline.py"
                --neura "$<TARGET_FILE:neura>" --source "${CMAKE_CURRENT_SOURCE_DIR}"
                --openssl "${NEURA_SERVER_TEST_OPENSSL}")
            # Its cases end within half a second of a deadline, which a client that shares its
            # processor with other tests cannot keep: beside four busy processes on a macOS x86-64
            # runner one ended 534 ms late. It runs with no other test beside it. Its limit leaves room for
            # tcp-send's retry in both tiers, each a second live run with four times the deadline (60 s at tier 0,
            # 24 s at tier 2) besides its replay: 300 s and two times 60 s plus a replay of as long, 540 s, rounded.
            set_tests_properties(stdlib-net-rpc-deadline PROPERTIES TIMEOUT 600 RUN_SERIAL TRUE)
        endif()
    endif()
    file(GLOB stdlib_areas LIST_DIRECTORIES true CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/stdlib/*")
    foreach(area_dir IN LISTS stdlib_areas)
        if(NOT IS_DIRECTORY "${area_dir}")
            continue()
        endif()
        get_filename_component(area "${area_dir}" NAME)
        # Std.Data.Sql's tests need the SQL providers (--sql-pool).
        if(area STREQUAL "sql" AND NOT TARGET neura_sql)
            continue()
        endif()
        # The test files that run as entries of their own, stdlib-<area>-<file>:
        # without the JIT, one entry of the whole area ran for hours, alone at
        # the end of the slower targets' suites.
        # The files chosen are the largest by step count in a Linux CI log
        # (docs/ContinuousIntegration.md, "Test inventories").
        set(split_files)
        if(area STREQUAL "crypto-pqc")
            set(split_files slh-dsa-sign-fast-tests slh-dsa-sign-sha2-small-tests slh-dsa-sign-shake-128s-tests
                slh-dsa-sign-shake-192s-tests slh-dsa-sign-shake-256s-tests)
        endif()
        if(area STREQUAL "crypto-asymmetric")
            set(split_files rsa-tests ecdsa-tests hpke-p-tests hpke-x-tests)
        endif()
        if(area STREQUAL "crypto-advanced")
            set(split_files oprf-suites-tests bulletproofs-wide-tests bulletproofs-aggregate-tests)
        endif()
        if(area STREQUAL "character")
            set(split_files names-tests exhaustive-tests)
        endif()
        if(area STREQUAL "crypto-core")
            set(split_files lock-tests generic-lock-tests)
        endif()
        if(area STREQUAL "net-http-proto")
            set(split_files hpack-tests)
        endif()
        # One entry per protocol family of the mutation fuzzing; stdlib-net-fuzz itself runs HTTP/1.
        if(area STREQUAL "net-fuzz")
            set(split_files h2-tests ws-tests sse-tests grpc-tests multipart-tests)
        endif()
        string(REPLACE ";" "," skipped "${split_files}")
        if(area STREQUAL "net-http-proto" AND NOT TARGET neura_nghttp2)
            # The native codec test covers typed Unsupported in this configuration.
            set(split_files)
        endif()
        # The mutation fuzzing also runs each input alone under a step budget proportional to its length
        # (tests/fuzz/README.md, "The HTTP mutation tests"), after the area's own run of the file.
        set(area_wrapper)
        if(area STREQUAL "net-fuzz")
            set(area_wrapper "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/stdlib/net-fuzz/budget.py"
                --neura "${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
                --file "${CMAKE_CURRENT_SOURCE_DIR}/tests/stdlib/net-fuzz/http1-tests.nra"
                --work "${CMAKE_CURRENT_BINARY_DIR}/stdlib-tests/${area}-budget" --)
        endif()
        add_test(NAME stdlib-${area} COMMAND ${area_wrapper} ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
            "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/stdlib-tests/${area}"
            "-DAREA=${area}"
            "-DNATIVE_TEST_DIR=${neura_native_test_dir}"
            "-DSKIP_FILES=${skipped}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/stdlib/area.cmake"
        )
        set_tests_properties(stdlib-${area} PROPERTIES FIXTURES_REQUIRED stdlib)
        foreach(file IN LISTS split_files)
            string(REGEX REPLACE "-tests$" "" part "${file}")
            set(supported_wrapper)
            if(area STREQUAL "crypto-core")
                set(supported_wrapper "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/stdlib/crypto-core/locked-supported.py" --)
            endif()
            if(area STREQUAL "net-fuzz")
                set(supported_wrapper "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/stdlib/net-fuzz/budget.py"
                    --neura "${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
                    --file "${CMAKE_CURRENT_SOURCE_DIR}/tests/stdlib/net-fuzz/${file}.nra"
                    --work "${CMAKE_CURRENT_BINARY_DIR}/stdlib-tests/${area}-${part}-budget" --)
            endif()
            add_test(NAME stdlib-${area}-${part} COMMAND ${supported_wrapper} ${CMAKE_COMMAND}
                "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
                "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
                "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/stdlib-tests/${area}-${part}"
                "-DAREA=${area}"
                "-DNATIVE_TEST_DIR=${neura_native_test_dir}"
                "-DONLY_FILE=${file}"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/stdlib/area.cmake"
            )
            set_tests_properties(stdlib-${area}-${part} PROPERTIES FIXTURES_REQUIRED stdlib)
            if(area STREQUAL "crypto-core")
                set_tests_properties(stdlib-${area}-${part} PROPERTIES SKIP_RETURN_CODE 77)
            endif()
        endforeach()
    endforeach()

    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        # The VMClock reader against a shim preloaded over libc's open, close
        # and pread. Registered only in builds without AddressSanitizer:
        # interposing libc under the sanitizer runtime is not reliable. With
        # the runtime preloaded first, Tier 2's sanitizer jobs (run 46216579390)
        # passed the four neura_backend_tests modes but failed recovery and
        # short-read, the two modes that need the reader to see a changed
        # generation from neura_vmclock_recovery_test; every mode passes in
        # the builds without sanitizers, which cover the reader logic.
        if(NOT CMAKE_CXX_FLAGS MATCHES "-fsanitize=([^ ]*,)?address")
            add_library(neura_vmclock_test_shim SHARED tests/backend/host/vmclock-shim.c)
            target_link_libraries(neura_vmclock_test_shim PRIVATE ${CMAKE_DL_LIBS})
            foreach(mode IN ITEMS denied counter unknown-version read-error)
                add_test(NAME backend-generation-vmclock-${mode} COMMAND ${CMAKE_COMMAND} -E env
                    "LD_PRELOAD=$<TARGET_FILE:neura_vmclock_test_shim>" "VMCLOCK_MODE=${mode}"
                    "$<TARGET_FILE:neura_backend_tests>" host "${CMAKE_CURRENT_SOURCE_DIR}"
                    entropy_comes_from_the_system_generator)
            endforeach()
            add_executable(neura_vmclock_recovery_test tests/host-standalone/vmclock-recovery.cpp)
            target_link_libraries(neura_vmclock_recovery_test PRIVATE neura_nvm)
            neura_target_defaults(neura_vmclock_recovery_test)
            foreach(mode IN ITEMS recovery short-read short-always)
                add_test(NAME backend-generation-vmclock-${mode} COMMAND ${CMAKE_COMMAND} -E env
                    "LD_PRELOAD=$<TARGET_FILE:neura_vmclock_test_shim>" "VMCLOCK_MODE=${mode}"
                    "$<TARGET_FILE:neura_vmclock_recovery_test>")
            endforeach()
        endif()
        add_test(NAME backend-secret-memory-supported COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/stdlib/crypto-core/locked-supported.py" --bytes 1048576 --
            "$<TARGET_FILE:neura_backend_tests>" secret_memory "${CMAKE_CURRENT_SOURCE_DIR}")
        set_tests_properties(backend-secret-memory-supported PROPERTIES SKIP_RETURN_CODE 77)
    endif()

    # The desktop suite uses pinned Electron and Node. Linux runs under Xvfb;
    # Windows runs in a desktop session. The Electron tests share the desktop.
    set(NEURA_DESKTOP_ENGINE "" CACHE FILEPATH
        "The pinned Electron 45.3.3 executable; when set, the desktop tests are registered")
    if(NEURA_DESKTOP_ENGINE)
        if(NOT EXISTS "${NEURA_DESKTOP_ENGINE}")
            message(FATAL_ERROR "NEURA_DESKTOP_ENGINE names no file: ${NEURA_DESKTOP_ENGINE}")
        endif()
        find_program(NEURA_DESKTOP_NODE node REQUIRED)
        if(NOT WIN32)
            find_program(NEURA_DESKTOP_XVFB_RUN xvfb-run REQUIRED)
        endif()
        set(neura_desktop_tests "${CMAKE_CURRENT_SOURCE_DIR}/tests/desktop")
        add_test(NAME desktop-native-child COMMAND "${NEURA_DESKTOP_NODE}" --test
            "${neura_desktop_tests}/native_child_test.js" "${neura_desktop_tests}/bridge_test.js")
        add_test(NAME desktop-shell COMMAND "${Python3_EXECUTABLE}" -X utf8 "${neura_desktop_tests}/run_shell_test.py"
            "${NEURA_DESKTOP_ENGINE}" --node "${NEURA_DESKTOP_NODE}"
            --case shell --case child-mismatch --case child-close --case child-quit
            --case child-crash)
        set(neura_desktop_renderer_args)
        if(EXISTS "${NEURA_WEB_RUNTIME_DIR}/nvm.wasm")
            set(neura_desktop_renderer_args --wasm "${NEURA_WEB_RUNTIME_DIR}")
        endif()
        add_test(NAME desktop-app COMMAND "${Python3_EXECUTABLE}" -X utf8 "${neura_desktop_tests}/run_app_test.py"
            "${NEURA_DESKTOP_ENGINE}" --node "${NEURA_DESKTOP_NODE}" --neura "$<TARGET_FILE:neura>" ${neura_desktop_renderer_args})
        add_test(NAME desktop-package COMMAND "${Python3_EXECUTABLE}" -X utf8 "${neura_desktop_tests}/run_package_test.py"
            "${NEURA_DESKTOP_ENGINE}" --neura "$<TARGET_FILE:neura>")
        set_tests_properties(desktop-native-child desktop-shell desktop-app desktop-package PROPERTIES
            RUN_SERIAL TRUE LABELS desktop WORKING_DIRECTORY "${neura_desktop_tests}")
        set_tests_properties(desktop-app desktop-package PROPERTIES TIMEOUT 1200)
        if(WIN32)
            # Without an unlocked interactive desktop these drivers run what
            # needs no window, then report the Electron cases as skipped
            # (tests/desktop/windows_desktop.py), which the CI report refuses.
            set_tests_properties(desktop-shell desktop-app desktop-package PROPERTIES SKIP_RETURN_CODE 77)
        endif()
    else()
        message(STATUS "NEURA_DESKTOP_ENGINE is not set: the desktop tests are not registered "
            "(desktop-native-child, desktop-shell, desktop-app, desktop-package)")
    endif()

    add_test(NAME c-import COMMAND ${CMAKE_COMMAND}
        "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
        "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
        "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/c-import-tests"
        "-DNATIVE_DIR=${neura_native_test_dir}"
        "-DC_COMPILER=${CMAKE_C_COMPILER}"
        "-DCMAKE_AR=${CMAKE_AR}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/c-import/c-import.cmake"
    )
    set_tests_properties(c-import PROPERTIES FIXTURES_REQUIRED stdlib)
    if(WIN32)
        add_test(NAME c-import-windows-coff COMMAND ${CMAKE_COMMAND}
            "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
            "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
            "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/c-import-windows-coff-tests"
            "-DC_COMPILER=${CMAKE_C_COMPILER}"
            "-DCOFF_ARCHIVER=${CMAKE_AR}"
            "-DPYTHON=${Python3_EXECUTABLE}"
            "-DIMPORT_LIBRARY=$<TARGET_LINKER_FILE:neura_test_mathops_shared>"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/c-import/windows-coff.cmake")
        set_tests_properties(c-import-windows-coff PROPERTIES FIXTURES_REQUIRED stdlib)
    endif()

    set(native_replay_options)
    if(TARGET neura_launcher AND NOT WIN32)
        list(APPEND native_replay_options "-DNATIVE_TOOLCHAIN=$<TARGET_FILE:neura>")
    endif()
    add_test(NAME native-replay COMMAND ${CMAKE_COMMAND}
        "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
        "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
        "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/native-replay"
        "-DNATIVE_DIR=${neura_native_test_dir}"
        ${native_replay_options}
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/native/replay.cmake"
    )
    set_tests_properties(native-replay PROPERTIES FIXTURES_REQUIRED stdlib)

    # Cost baseline of representative library workloads (tests/benchmarks).
    add_test(NAME benchmarks COMMAND ${CMAKE_COMMAND}
        "-DNEURA=${CMAKE_CURRENT_BINARY_DIR}/stdlib-install/prefix/bin/neura${CMAKE_EXECUTABLE_SUFFIX}"
        "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
        "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/benchmarks"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/benchmarks/run.cmake"
    )
    set_tests_properties(benchmarks PROPERTIES FIXTURES_REQUIRED stdlib)

    add_test(NAME ir-optimization-cli COMMAND ${CMAKE_COMMAND}
        "-DNEURA=$<TARGET_FILE:neura>"
        "-DPYTHON=${Python3_EXECUTABLE}"
        "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
        "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/ir-optimization-tests"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/ir-optimization/cli.cmake"
    )
    add_test(NAME ir-optimization-number-sorts COMMAND ${CMAKE_COMMAND}
        "-DNEURA=$<TARGET_FILE:neura>"
        "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
        "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/ir-optimization-number-sorts-tests"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/ir-optimization/number-sorts.cmake"
    )

    # The runtime service (docs/design/Service030.md): the protocol codec.
    add_executable(neura_service_protocol_tests tests/service/protocol_tests.cpp)
    target_link_libraries(neura_service_protocol_tests PRIVATE neura_service_protocol)
    neura_target_defaults(neura_service_protocol_tests)
    add_test(NAME service-unit-protocol COMMAND neura_service_protocol_tests)
    if(NOT WIN32 OR NEURA_WINDOWS_SERVICE)
        # The cached environment readers abort while the environment is held.
        add_executable(neura_service_environment_tests tests/service/environment_tests.cpp)
        target_link_libraries(neura_service_environment_tests PRIVATE neura_nvm)
        neura_target_defaults(neura_service_environment_tests)
        add_test(NAME service-unit-environment COMMAND neura_service_environment_tests)
    endif()
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        # A test driver that plays the supervisor of one worker. The suites
        # read /proc and use memfd_create: Linux is the qualified platform.
        # On macOS the service builds but these suites do not run.
        add_executable(neura_service_worker_driver tests/service/worker_driver.cpp)
        target_link_libraries(neura_service_worker_driver PRIVATE neura_cli_core)
        target_include_directories(neura_service_worker_driver PRIVATE src)
        neura_target_defaults(neura_service_worker_driver)
        add_test(NAME service-worker COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/service/service.py" worker "$<TARGET_FILE_DIR:neura>"
            "$<TARGET_FILE:neura_service_worker_driver>")
        set_tests_properties(service-worker PROPERTIES TIMEOUT 600)
        # The service end to end, one suite per test (tests/service/service.py).
        foreach(suite IN ITEMS cli-options off-default protocol run parity control login isolation)
            add_test(NAME service-${suite} COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/service/service.py" ${suite} "$<TARGET_FILE_DIR:neura>")
            set_tests_properties(service-${suite} PROPERTIES TIMEOUT 600)
            # A GPU build's refusal of a graph device names --gpu=off.
            if(NEURA_HAS_GPU)
                set_tests_properties(service-${suite} PROPERTIES ENVIRONMENT "NEURA_TEST_GPU_BUILD=1")
            endif()
        endforeach()
    elseif(WIN32 AND NEURA_WINDOWS_SERVICE)
        neura_windows_hook(service_tests)
    endif()

    # The install lifecycle (docs/Install.md): version source, the data
    # formats, and the commands against an install made from a release
    # archive. None needs the network, root, or a terminal.
    add_executable(neura_lifecycle_tests tests/lifecycle/unit_tests.cpp)
    target_link_libraries(neura_lifecycle_tests PRIVATE neura_lifecycle neura_cli_registry)
    neura_target_defaults(neura_lifecycle_tests)
    foreach(suite IN ITEMS sha256 semver release-metadata marker manifest journal generation lease)
        add_test(NAME lifecycle-unit-${suite} COMMAND neura_lifecycle_tests ${suite})
    endforeach()
    add_test(NAME version-consistency COMMAND ${CMAKE_COMMAND}
        "-DNEURA=$<TARGET_FILE:neura>"
        "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/lifecycle/version.cmake"
    )
    # The scenario suites of the 0.3 lifecycle (docs/design/Lifecycle030.md).
    # The sanitizer jobs raise the limit: lifecycle-update took 3,527 s of its
    # 5,400 there (900 s times their scale of 6, Tier 2 run 46216579390) and
    # reached it in the next run (46275845565).
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    set(NEURA_LIFECYCLE_TEST_TIMEOUT 900 CACHE STRING
        "Time limit in seconds of each lifecycle-<suite> test, before NEURA_TEST_TIMEOUT_SCALE")
    foreach(suite IN ITEMS archives install bootstrap update migrate doctor components uninstall service neurad)
        add_test(NAME lifecycle-${suite} COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/lifecycle/scenarios.py" ${suite}
            "${CMAKE_CURRENT_BINARY_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/lifecycle-${suite}-tests" "${CMAKE_COMMAND}")
        set_tests_properties(lifecycle-${suite} PROPERTIES TIMEOUT "${NEURA_LIFECYCLE_TEST_TIMEOUT}")
    endforeach()

    get_property(neura_tests DIRECTORY PROPERTY TESTS)
    list(REMOVE_ITEM neura_tests gpu-device gpu-cli)
    foreach(test IN LISTS neura_tests)
        set_property(TEST "${test}" APPEND PROPERTY ENVIRONMENT "NEURA_GPU=off")
    endforeach()
    # The submodule tests never invoke Neura. CMake 3.28 also allows
    # applying the same environment to tests declared in its directory.
    if(CMAKE_VERSION VERSION_GREATER_EQUAL "3.28")
        get_property(libclang_tests DIRECTORY "${NEURA_LIBCLANG_DIR}" PROPERTY TESTS)
        foreach(test IN LISTS libclang_tests)
            set_property(TEST "${test}" DIRECTORY "${NEURA_LIBCLANG_DIR}"
                APPEND PROPERTY ENVIRONMENT "NEURA_GPU=off")
        endforeach()
    endif()
endif()

# A slower target (the CI runners of docs/ContinuousIntegration.md, "Time
# limits") multiplies every test's time limit by one whole number instead of
# editing each limit. A test without a TIMEOUT property has CTest's default,
# DART_TESTING_TIMEOUT, which is multiplied too. The scale is also given to
# each test as NEURA_TEST_TIMEOUT_SCALE, for suites with limits of their own.
set(NEURA_TEST_TIMEOUT_SCALE 1 CACHE STRING
    "A whole number every test's time limit is multiplied by, for slower machines")
if(BUILD_TESTING)
    if(NOT NEURA_TEST_TIMEOUT_SCALE MATCHES "^[1-9][0-9]*$")
        message(FATAL_ERROR "NEURA_TEST_TIMEOUT_SCALE must be a whole number of 1 or more, not '${NEURA_TEST_TIMEOUT_SCALE}'")
    endif()
    set(neura_default_timeout 1500)
    if(DART_TESTING_TIMEOUT MATCHES "^[1-9][0-9]*$")
        set(neura_default_timeout "${DART_TESTING_TIMEOUT}")
    endif()
    # In the submodule's directory a test property is addressed with
    # DIRECTORY, which CMake 3.28 introduced.
    function(neura_scale_test_timeouts)
        get_property(tests DIRECTORY ${ARGN} PROPERTY TESTS)
        if(ARGN)
            set(where DIRECTORY ${ARGN})
        endif()
        foreach(test IN LISTS tests)
            get_property(limit TEST "${test}" ${where} PROPERTY TIMEOUT)
            if(NOT limit)
                set(limit "${neura_default_timeout}")
            endif()
            math(EXPR limit "${limit} * ${NEURA_TEST_TIMEOUT_SCALE}")
            set_property(TEST "${test}" ${where} PROPERTY TIMEOUT "${limit}")
            set_property(TEST "${test}" ${where}
                APPEND PROPERTY ENVIRONMENT "NEURA_TEST_TIMEOUT_SCALE=${NEURA_TEST_TIMEOUT_SCALE}")
        endforeach()
    endfunction()
    neura_scale_test_timeouts()

    # This intentionally lists the focused scheduler changes and their legacy
    # boundary checks, not the production qualification or performance suite.
    set(neura_scheduler_diagnostics
        nvm-resource-budget nvm-scoped-request-escrow nvm-internal-parallel-trace nvm-parallel-workers nvm-internal-resident-scope
        nvm-resident-issue-admission nvm-resident-receipt-table nvm-resident-vm-spawn-replay nvm-resident-vm-sibling-replay nvm-resident-vm-close-replay nvm-resident-fifo-replay nvm-internal-owned-turn nvm-resident-heap-access nvm-internal-resident-pair-mailbox
        backend-concurrent-trace backend-concurrent-heap backend-concurrent-gc backend-concurrent-edge-cards backend-concurrent-object-mark backend-gc-journal backend-gc-journal-run backend-minor-gc backend-generational-gc
        nvm-mutator-rendezvous nvm-rendezvous-roots nvm-h1-host-join-roots nvm-private-heap-read-gate nvm-internal-shared-heap-proof
        nvm-parallel-channel nvm-parallel-select nvm-scalar-pair nvm-worker-channel-wake nvm-channel-claim-replay nvm-observable-channel-stream nvm-observable-cancel-batch nvm-observable-scope-deadline nvm-observable-clock-checkpoint nvm-observable-ordinary-async-host nvm-observable-mixed-async-scope nvm-observable-cancellable-host-choice nvm-worker-join-completion nvm-internal-channel-replay
        nvm-private-heap-permit nvm-copied-private-read nvm-live-private-read nvm-resident-channel-replay nvm-resident-observable-stream nvm-resident-host-replay nvm-copied-private-write nvm-worker-region-arena
        nvm-worker-wide-arena nvm-worker-wide-rollback
        nvm-escrow-root-packets nvm-ordinary-escrow-gc nvm-resident-escrow-safepoint nvm-wide-ordinary-escrow-gc
        nvm-resident-escrow-safepoint-4 nvm-resident-escrow-safepoint-8
        nvm-blocking-pool nvm-dns-blocking nvm-dns-blocking-unsupported nvm-host-completion-bridge
        nvm-wait-source nvm-wait-source-epoll nvm-wait-source-io-uring nvm-stepped-host-reactor
        server-request-dispatcher server-runner-diagnostics server-request-execution
        server-worker-wire server-worker-channel server-worker-mux server-worker-mux-socket
        server-worker-mux-loop server-mux-bodyless-app server-mux-service-replay
        server-native-app-response-fixture server-versioned-app-root server-initialized-app-seed server-scoped-heap-app
        server-scoped-app-replay server-dynamic-scoped-app server-prepared-scoped-app server-prepared-scoped-embedding server-prepared-scoped-replay server-prepared-outbound-stream server-scoped-stream-loopback server-prepared-scoped-stream server-prepared-scoped-duplex server-private-staged-service-runner server-private-staged-service-canary
        nvm-prepared-benchmark-compatibility nvm-linux-release-evidence nvm-prepared-lifecycle-evidence
        nvm-parallel-task-lifecycle-model nvm-parallel-heap-gate-model nvm-reference-pair-reservation-model nvm-parallel-replay-model
        concurrency-legacy-traces nvm-internal-reference-replay nvm-bounded-replay-qualification nvm-reference-root-audit
        nvm-reference-stage-contract nvm-w1-benchmark-accounting nvm-w1-benchmark-eligibility nvm-w2-response-contract
        nvm-w3-response-contract nvm-w2-w3-dependency-preflight nvm-w4-response-contract nvm-w5-idle-contract nvm-w6-overload-contract nvm-w6-overload-driver
        nvm-w7-write-contract nvm-w8-auth-contract nvm-w9-stream-contract nvm-w10-soak-contract nvm-w10-soak-driver)
    foreach(test IN LISTS neura_scheduler_diagnostics)
        if(TEST "${test}")
            set_property(TEST "${test}" APPEND PROPERTY LABELS nvm-scheduler-diagnostics)
        endif()
    endforeach()
    # These check what a collection does to parked frames, escrow packets and
    # replays, in programs that hold a few hundred cells: they run at the
    # 256-cell collection window (the default is 32,768, RunLimits).
    foreach(test IN ITEMS nvm-resident-retained-field nvm-resident-escrow-safepoint-4 nvm-resident-escrow-safepoint-8
            nvm-internal-reference-replay nvm-bounded-replay-qualification
            server-private-scoped-lookup-reviewed-http-host-governance)
        if(TEST "${test}")
            set_property(TEST "${test}" APPEND PROPERTY ENVIRONMENT NEURA_GC_WINDOW=256)
        endif()
    endforeach()
    # The longest tests start first under ctest --parallel, so they overlap
    # the many short ones instead of running alone at the end. The costs are
    # their seconds on the x86_64 Linux CI runner (release trial 16); a
    # split area's parts share its cost by their step counts, those of the
    # tier3 suite by the times of their tests in a Release build, and the three
    # parts of the former stdlib-crypto-pqc-slh-dsa-sign-shake-small by
    # SHAKE-128s's measured share of its steps and an estimate for the others.
    # pointer-qualification to backend-heap-semantic-limit are the long tests
    # of Tier 1's sanitizer core: their seconds are from a Release build on
    # another machine, and only their order matters.
    set(neura_test_costs
        stdlib-crypto-pqc 300 stdlib-crypto-pqc-slh-dsa-sign-shake-192s 170
        stdlib-crypto-pqc-slh-dsa-sign-shake-256s 155 stdlib-crypto-pqc-slh-dsa-sign-shake-128s 75
        stdlib-crypto-pqc-slh-dsa-sign-sha2-small 300 stdlib-crypto-pqc-slh-dsa-sign-fast 200
        decompiler-behavior-trace-replay 290 decompiler-behavior-scalar-equivalence 112
        stdlib-crypto-asymmetric-rsa 150 stdlib-crypto-asymmetric-ecdsa 130 stdlib-crypto-asymmetric-hpke-p 110
        stdlib-crypto-asymmetric 70 app-ui-reconcile 450 stdlib-character-names 230 stdlib-character-exhaustive 160
        backend-tier3-1 27 backend-tier3-2 28 backend-tier3-3 21 backend-tier3-4 49 backend-tier3-5 9
        backend-tier3-6 30 backend-tier3-7 57 backend-tier3-8 43 backend-tier3-9 37 backend-tier3-10 11
        backend-tier3-11 44 backend-tier3-12 22
        pointer-qualification 100 backend-heap-atomic-pointer 45 backend-concurrency 44
        backend-heap-soft-window 43 concurrency-tiers-monitors 41
        backend-heap-semantic-limit 30
        program-fuzz 370 lifecycle-update 360 decompiler-lift 350 stdlib-crypto-pki 330
        expressions-equivalence 300 stdlib-crypto-advanced-oprf-suites 110 stdlib-crypto-advanced 90
        lift-corpus 260 stdlib-crypto-token 250
        backend-placement 240 ir-optimization-behavior 220 ir-optimization-number-sorts 200 lift-floats 175 backend-fleet 150
        stdlib-crypto-enclave 150)
    while(neura_test_costs)
        list(POP_FRONT neura_test_costs test cost)
        if(TEST "${test}")
            set_property(TEST "${test}" PROPERTY COST "${cost}")
        endif()
    endwhile()
    if(CMAKE_VERSION VERSION_GREATER_EQUAL "3.28" AND NEURA_SDK)
        neura_scale_test_timeouts("${NEURA_LIBCLANG_DIR}")
    endif()
endif()
