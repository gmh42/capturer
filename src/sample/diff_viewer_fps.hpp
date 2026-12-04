#pragma once

#include <chrono>
#include <cstddef>
#include <optional>

namespace capturer::sample {

class ViewerFpsCounter {
public:
    using Clock = std::chrono::steady_clock;

    explicit ViewerFpsCounter(Clock::time_point start) : interval_start_(start) {}

    std::optional<double> update(Clock::time_point now, bool displayed_frame) {
        if (displayed_frame) ++frames_;
        const auto elapsed = now - interval_start_;
        if (elapsed < std::chrono::seconds(1)) return std::nullopt;
        const double fps = static_cast<double>(frames_) / std::chrono::duration<double>(elapsed).count();
        frames_ = 0;
        interval_start_ = now;
        return fps;
    }

private:
    Clock::time_point interval_start_;
    std::size_t frames_ = 0;
};

}  // namespace capturer::sample
