#include "server/prepared_scoped_supervisor.hpp"

#ifdef __linux__

#include "server/prepared_scoped_worker.hpp"

namespace neura::server {

int run_prepared_scoped_supervisor_child(int argc, char** argv) {
    return worker::run_prepared_reviewed_scoped_app(argc, argv, [](int descriptor, ScopedAppProfileV1 profile,
           std::size_t bank_size) -> std::unique_ptr<worker::PreparedScopedFixture> {
        return std::make_unique<detail::PreparedScopedWorker<>>(descriptor, std::move(profile), bank_size);
    });
}

} // namespace neura::server
#endif // __linux__
