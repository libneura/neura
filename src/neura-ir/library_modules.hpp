#pragma once

// The standard library modules that lowering reaches by path, without an
// import in the source (Lowering::library_module): the support of a language
// feature, such as a variadic call, `print`, a task scope, a `using`
// statement or a derived JSON codec. Lowering accepts only the modules listed
// here, and the file that reaches one gains a `$concurrent` dependency on it;
// the linker accepts that dependency in a library file of a .nir only on a
// module listed here.

#include <algorithm>
#include <string_view>

namespace neura {

struct LibraryModule {
    std::string_view path;
    std::string_view module;
};

inline constexpr LibraryModule library_modules[] = {
    {"std/app.nra", "App"},
    {"std/app/endpoints.nra", "Endpoints"},
    {"std/concurrent/channel.nra", "Channel"},
    {"std/encoding/json.nra", "Json"},
    {"std/net/endpoint-client.nra", "EndpointClient"},
    {"std/net/endpoint-streams.nra", "EndpointStreams"},
    {"std/net/endpoint-tasks.nra", "EndpointTasks"},
    {"std/net/bridge.nra", "Bridge"},
    {"std/desktop.nra", "Desktop"},
    {"std/program.nra", "Program"},
    {"std/collections/iterator.nra", "Iterator"},
    {"std/collections/frozen.nra", "Frozen"},
    {"std/collections/sequence.nra", "Sequence"},
    {"std/concurrent/scope.nra", "Scope"},
    {"std/concurrent/task.nra", "Task"},
    {"std/core/arithmetic.nra", "Arithmetic"},
    {"std/core/error.nra", "Error"},
    {"std/core/optional.nra", "Optional"},
    {"std/core/result.nra", "Result"},
    {"std/core/unit.nra", "Unit"},
    {"std/core/variadic.nra", "Variadic"},
    {"std/data/sql.nra", "Sql"},
    {"std/encoding/json-codec-support.nra", "JsonCodecSupport"},
    {"std/io/closeable.nra", "Closeable"},
    {"std/io/console.nra", "Console"},
    {"std/io/internal/close-outcome.nra", "CloseOutcome"},
    {"std/reflect/core/type-info.nra", "TypeInfo"},
    {"std/ui.nra", "Ui"},
    {"std/ui/internal/build.nra", "Build"},
    {"std/ui/route-codec.nra", "RouteCodec"},
};

inline bool library_module_listed(std::string_view path, std::string_view module) {
    return std::ranges::any_of(library_modules, [&](const LibraryModule& entry) {
        return entry.path == path && entry.module == module;
    });
}

} // namespace neura
