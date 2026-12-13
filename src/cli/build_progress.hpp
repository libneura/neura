#pragma once

#include "util/build_progress.hpp"

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace neura::cli {

// One invocation of the compiler owns the last line until it commits it
// to scrollback. Never move up the screen or take over the terminal.
class BuildProgress final : public progress::Listener {
public:
    BuildProgress(bool animate, bool verbose);
    ~BuildProgress();
    void stop(bool success);
    void summary(std::string_view output) const;

private:
    using Clock = std::chrono::steady_clock;
    Clock::time_point start_ = Clock::now();
    progress::Listener* previous_ = progress::listener;
    std::mutex mutex_;
    std::condition_variable wake_;
    bool stopped_ = false;
    std::thread animator_;
    std::string directory_;
    const bool verbose_;
    std::optional<progress::Stage> stage_;
    std::string current_;
    std::string visible_;
    std::string overview_;
    unsigned examples_ = 0;
    unsigned passes_ = 0;
    unsigned frame_ = 0;
    std::size_t drawn_width_ = 0;
    Clock::time_point next_detail_{};

    void event(progress::Stage stage, std::string_view action, std::string_view name, const Span* site,
               progress::Kind kind) override;
    void flush() override;
    void commit(bool success);
    void write_line(std::string_view text, bool live);
    void draw();
    void animate();
    std::string elapsed() const;
};

} // namespace neura::cli
