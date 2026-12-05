# The server components on Windows: the OpenSSL 4.1 TLS adapter of the
# server listeners, and HTTP/2 over the pinned nghttp2. Both libraries are
# the static builds that packaging/build-server-components.ps1 makes from
# the sources packaging/server-components.lock.toml pins; configuring never
# downloads them. PostgreSQL on Windows is a limit of Neura 0.3.1 (CMakeLists.txt).

# From the Windows branch of NEURA_ENABLE_SERVER_TLS, after OpenSSL 4.1 was
# found and after neura_windows_server_libraries: the TLS listener adapter
# (src/server/http_tls.cpp, Winsock in its _WIN32 branches), and
# neura_openssl, the target the TLS tests link on every host.
macro(neura_windows_server_tls)
    add_library(neura_openssl INTERFACE)
    target_link_libraries(neura_openssl INTERFACE OpenSSL::SSL OpenSSL::Crypto crypt32 ws2_32 user32 advapi32)

    add_library(neura_server_tls STATIC "${PROJECT_SOURCE_DIR}/src/server/http_tls.cpp")
    target_include_directories(neura_server_tls PUBLIC "${PROJECT_SOURCE_DIR}/src")
    target_link_libraries(neura_server_tls PRIVATE neura_server_http neura_openssl PUBLIC neura_platform ws2_32)
    neura_target_defaults(neura_server_tls)
    # PUBLIC: neura-server-host (server_host.cpp) tests the macro too, to refuse
    # --tls-listen in a build without the adapter, and links this library.
    target_compile_definitions(neura_server_listeners PUBLIC NEURA_SERVER_TLS_ENABLED)
    target_link_libraries(neura_server_listeners PRIVATE neura_server_tls)
endmacro()

# From NEURA_ENABLE_SERVER_HTTP2 on Windows: the same pinned nghttp2 as on
# POSIX, under NEURA_NGHTTP2_ROOT. Its CMake build names the static library
# nghttp2.lib (nghttp2_static.lib in some versions), and its consumers need
# NGHTTP2_STATICLIB so the headers do not declare dllimport.
macro(neura_windows_server_http2)
    if(NOT NEURA_NGHTTP2_ROOT)
        message(FATAL_ERROR "NEURA_ENABLE_SERVER_HTTP2 needs NEURA_NGHTTP2_ROOT, the install prefix of the "
            "nghttp2 build packaging/server-components.lock.toml pins")
    endif()
    find_path(NEURA_NGHTTP2_INCLUDE_DIR nghttp2/nghttp2.h PATHS "${NEURA_NGHTTP2_ROOT}/include" NO_DEFAULT_PATH)
    find_library(NEURA_NGHTTP2_LIBRARY NAMES nghttp2 nghttp2_static
        PATHS "${NEURA_NGHTTP2_ROOT}/lib" NO_DEFAULT_PATH)
    if(NOT NEURA_NGHTTP2_INCLUDE_DIR OR NOT NEURA_NGHTTP2_LIBRARY)
        message(FATAL_ERROR "No static nghttp2 (include/nghttp2/nghttp2.h and lib/nghttp2.lib) under "
            "${NEURA_NGHTTP2_ROOT}")
    endif()
    file(STRINGS "${NEURA_NGHTTP2_INCLUDE_DIR}/nghttp2/nghttp2ver.h" neura_nghttp2_version_line
        REGEX "^#define NGHTTP2_VERSION \"")
    string(REGEX REPLACE "^#define NGHTTP2_VERSION \"([^\"]*)\".*" "\\1" neura_nghttp2_version
        "${neura_nghttp2_version_line}")
    file(READ "${PROJECT_SOURCE_DIR}/packaging/server-components.lock.toml" neura_component_lock)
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
    add_library(neura_nghttp2 INTERFACE)
    target_include_directories(neura_nghttp2 INTERFACE "${NEURA_NGHTTP2_INCLUDE_DIR}")
    target_compile_definitions(neura_nghttp2 INTERFACE NGHTTP2_STATICLIB)
    # NGHTTP2_NO_SSIZE_T removes the deprecated API whose callbacks are declared
    # with ssize_t, which MSVC's <sys/types.h> does not define; Neura uses only
    # the replacements (the *2 and nghttp2_ssize forms). The POSIX build sets
    # it too (CMakeLists.txt), so a deprecated call cannot return unseen.
    target_compile_definitions(neura_nghttp2 INTERFACE NGHTTP2_NO_SSIZE_T)
    target_link_libraries(neura_nghttp2 INTERFACE "${NEURA_NGHTTP2_LIBRARY}" ws2_32)
    target_link_libraries(neura_nvm PRIVATE neura_nghttp2)
    target_compile_definitions(neura_nvm PRIVATE NEURA_NVM_HTTP2)
    target_sources(neura_server_http PRIVATE "${PROJECT_SOURCE_DIR}/src/server/http2_connection.cpp")
    target_link_libraries(neura_server_http PUBLIC neura_nghttp2 Threads::Threads)
    target_compile_definitions(neura_server_http PUBLIC NEURA_SERVER_HTTP2_ENABLED)
endmacro()
