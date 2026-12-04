#include "capturer/capture/pipewire_capture.hpp"

#include <chrono>
#include <stdexcept>

namespace capturer::capture {

CaptureResult CapturePipeline::process_frame() {
    auto result = try_process_frame(std::chrono::seconds(10));
    if (!result) {
        throw std::runtime_error("timed out waiting for a captured frame");
    }
    return std::move(*result);
}

std::optional<CaptureResult> CapturePipeline::try_process_frame(std::chrono::milliseconds timeout) {
    auto current = backend_->capture_frame(timeout);
    if (!current) return std::nullopt;
    std::shared_ptr<capturer::image_processing::IProcessResult> result = processor_.process(previous_frame_, current);
    previous_frame_ = current;

    return CaptureResult{processor_.selected_name(), processor_.selected_backend(), std::move(current), std::move(result)};
}

}  // namespace capturer::capture
