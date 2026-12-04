#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <chrono>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "capturer/gpu/vulkan_runtime.hpp"
#include "capturer/frame/frame_info.hpp"
#include "capturer/image_processing/image_processor.hpp"

namespace capturer::capture {

using FramePtr = capturer::frame::FramePtr;

struct CaptureResult {
    std::string processor_name;
    capturer::image_processing::ProcessorBackend backend = capturer::image_processing::ProcessorBackend::None;
    FramePtr frame;
    std::shared_ptr<capturer::image_processing::IProcessResult> result;
};

class CaptureBackend {
public:
    virtual ~CaptureBackend() = default;
    virtual std::string name() const = 0;
    // A null frame means that no frame arrived before the timeout.
    virtual FramePtr capture_frame(std::chrono::milliseconds timeout) = 0;
};

class CapturePipeline {
public:
    CapturePipeline(std::unique_ptr<CaptureBackend> backend, capturer::image_processing::ImageProcessorDispatcher processor)
        : backend_(std::move(backend)), processor_(std::move(processor)) {}

    CaptureResult process_frame();
    std::optional<CaptureResult> try_process_frame(std::chrono::milliseconds timeout);
    std::string source_name() const { return backend_->name(); }

private:
    std::unique_ptr<CaptureBackend> backend_;
    capturer::image_processing::ImageProcessorDispatcher processor_;
    FramePtr previous_frame_;
};

}  // namespace capturer::capture
