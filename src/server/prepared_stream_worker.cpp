#include "server/prepared_stream_supervisor.hpp"

#ifdef __linux__
#include "server/prepared_stream_worker.hpp"

namespace neura::server {

int run_prepared_stream_supervisor_child(int argc, char** argv) {
    return worker::run_prepared_reviewed_stream(argc, argv, [](int descriptor, std::shared_ptr<const nvr::Image> image,
               std::size_t count) -> std::unique_ptr<worker::PreparedScopedFixture> {
        return std::make_unique<detail::outbound::Child>(descriptor, std::move(image), count);
    });
}

} // namespace neura::server
#endif // __linux__
