#include "build_progress.hpp"

#include "diagnostic_render.hpp"
#include "platform/console.hpp"
#include "platform/text.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <iostream>

namespace neura::cli {
namespace {

using progress::Kind;
using progress::Stage;
using namespace std::chrono_literals;

// One sweep in 300 ms. The timer and stage changes advance the same wave.
constexpr std::array wave{
    "█▅▂▁▁▁▁", "▇▇▃▁▁▁▁", "▄█▆▂▁▁▁", "▂▅█▅▂▁▁", "▁▂▆█▄▁▁",
    "▁▁▄█▆▂▁", "▁▁▂▅█▅▂", "▁▁▁▂▆█▄", "▁▁▁▁▃▇▇", "▁▁▁▁▂▅█",
};

std::string heading(Stage stage, bool narrow) {
    constexpr std::array labels{"Lex     ", "Parse   ", "NeuraIR ", "Optimize", "Circuit ", "Emit    "};
    const auto index = static_cast<std::size_t>(stage);
    std::string label = labels[index];
    if (narrow) label.resize(label.find_last_not_of(' ') + 1);
    return std::to_string(index + 1) + "/6  " + label + "  ";
}

std::string_view basename_of(std::string_view path) {
    return path.substr(path.find_last_of("/\\") + 1);
}

} // namespace

BuildProgress::BuildProgress(bool animate, bool verbose) : verbose_(verbose) {
    std::error_code error;
    const auto directory = std::filesystem::current_path(error);
    if (!error) directory_ = platform::utf8_path(directory) + "/";
    if (animate) {
        try {
            animator_ = std::thread([this] { this->animate(); });
        } catch (const std::system_error&) {
            // The build can still print the plain log without a timer thread.
        }
    }
    progress::listener = this;
}

BuildProgress::~BuildProgress() {
    stop(false);
}

void BuildProgress::stop(bool success) {
    {
        std::lock_guard lock(mutex_);
        if (stopped_) return;
        progress::listener = previous_;
        stopped_ = true;
        commit(success);
    }
    wake_.notify_one();
    if (animator_.joinable()) animator_.join();
}

std::string BuildProgress::elapsed() const {
    char text[40];
    std::snprintf(text, sizeof text, "%.3fs", std::chrono::duration<double>(Clock::now() - start_).count());
    return text;
}

void BuildProgress::summary(std::string_view output) const {
    std::cerr << "Built " + terminal_text(output) + " in " + elapsed() + "\n";
}

void BuildProgress::flush() {
    std::lock_guard lock(mutex_);
    commit(true);
}

void BuildProgress::write_line(std::string_view text, bool live) {
    // Reserve the final column to prevent a live row wrapping onto the next
    // one. Pad shorter replacements in display cells, not UTF-8 bytes.
    std::size_t limit = std::string::npos;
    if (animator_.joinable() && (live || !verbose_)) {
        const int columns = platform::terminal_columns(2).value_or(80);
        if (columns <= 15 && live) return;
        limit = static_cast<std::size_t>(std::max(1, columns - 1));
    }
    std::string prefix;
    if (live) {
        constexpr auto last = wave.size() - 1;
        const auto step = frame_ % (2 * last);
        prefix = wave[step <= last ? step : 2 * last - step];
    } else if (limit >= 54) {
        prefix = elapsed();
        if (prefix.size() < 7) prefix.insert(0, 7 - prefix.size(), ' ');
    }
    if (!prefix.empty()) prefix += "  ";
    const auto row = prefix + heading(*stage_, limit < 42) + std::string(text);
    std::size_t used = 0;
    auto line = terminal_text(row, limit, &used);
    if (limit != std::string::npos && line.size() < row.size()) {
        line = terminal_text(row, limit - 1, &used) + "…";
        ++used;
    }
    const auto old_width = std::min(limit, drawn_width_);
    if (old_width > used) line.append(old_width - used, ' ');
    if (drawn_width_) line.insert(0, 1, '\r');
    if (!live) line += '\n';
    std::cerr << line;
    drawn_width_ = live ? used : 0;
}

void BuildProgress::commit(bool success) {
    if (current_.empty()) return;
    // Keep the failing action in view immediately above its diagnostic.
    if (!verbose_ && success) {
        if (passes_) overview_ = std::to_string(passes_) + (passes_ == 1 ? " pass run" : " pass runs");
        if (stage_ == Stage::NeuraIR && overview_.empty()) overview_ = "Check types and control flow";
    }
    write_line(success && !overview_.empty() ? overview_ : current_, false);
    current_.clear();
    visible_.clear();
    overview_.clear();
    examples_ = passes_ = 0;
}

void BuildProgress::event(Stage stage, std::string_view action, std::string_view name, const Span* site, Kind kind) {
    // Consult the compiler's source map on the compilation thread, including
    // for file-level events which have no source span.
    if (!verbose_) {
        if (kind == Kind::Internal || (kind == Kind::File && !user_source(name))) return;
        if (site && !user_source(site->file)) return;
        // Discovery of imports and primitive wrappers can restart the front
        // end. Never reopen an earlier row in the compact display.
        if (stage_ && stage < *stage_) {
            if (stage_ == Stage::NeuraIR && stage == Stage::Lex) {
                // A fresh lowering attempt will report its variables again.
                overview_.clear();
                examples_ = 0;
            }
            return;
        }
    }

    if (name.starts_with(directory_)) name.remove_prefix(directory_.size());
    std::string text(action);
    if (!name.empty()) {
        text += ' ';
        text += name;
    }

    std::lock_guard lock(mutex_);
    const bool changed = stage_ != stage;
    if (verbose_ || changed) commit(true);
    stage_ = stage;
    bool highlight = false;
    if (!verbose_) {
        if (stage == Stage::Lex && kind == Kind::File) overview_ = basename_of(name);
        if (kind == Kind::Pass) ++passes_;
        if (kind == Kind::Declaration || kind == Kind::Variable || kind == Kind::Entry) {
            // Bound both the retained examples and the space taken by a
            // stage, even for files with thousands of declarations.
            highlight = examples_ == 0;
            if (examples_ < 2) {
                if (examples_) overview_ += " · ";
                overview_ += kind == Kind::Variable ? std::string(name) : text;
            } else if (examples_ == 2) {
                overview_ += " …";
            }
            ++examples_;
        }
    }
    if (site && !site->file.empty()) {
        if (verbose_ && text.size() < 37) text.resize(37, ' ');
        text += "  ";
        text += basename_of(site->file);
        text += ":" + std::to_string(site->line);
    }
    current_ = std::move(text);
    if (animator_.joinable() && (changed || highlight)) {
        visible_.clear();
        draw();
    }
}

void BuildProgress::draw() {
    const auto now = Clock::now();
    if (visible_.empty() || now >= next_detail_) {
        visible_ = current_;
        next_detail_ = now + 100ms;
    }
    write_line(visible_, true);
    ++frame_;
}

void BuildProgress::animate() {
    // Sample the latest action independently of the compiler's event rate.
    std::unique_lock lock(mutex_);
    while (!wake_.wait_for(lock, 33ms, [this] { return stopped_; })) {
        if (!current_.empty()) draw();
    }
}

} // namespace neura::cli
