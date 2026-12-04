#include "capturer/sample/desktop_capture.hpp"

#include <unistd.h>
#include <stdexcept>
#include <utility>

namespace capturer::sample {

DesktopFrame::~DesktopFrame() {
    if (dma_buf_fd >= 0) close(dma_buf_fd);
}

DesktopFrame::DesktopFrame(DesktopFrame&& other) noexcept {
    *this = std::move(other);
}

DesktopFrame& DesktopFrame::operator=(DesktopFrame&& other) noexcept {
    if (this == &other) return *this;
    if (dma_buf_fd >= 0) close(dma_buf_fd);
    width = other.width;
    height = other.height;
    stride = other.stride;
    storage = other.storage;
    pixels = std::move(other.pixels);
    dma_buf_fd = std::exchange(other.dma_buf_fd, -1);
    format = other.format;
    dma_buf_offset = other.dma_buf_offset;
    drm_modifier = other.drm_modifier;
    has_drm_modifier = other.has_drm_modifier;
    has_header = other.has_header;
    sequence = other.sequence;
    pts_ns = other.pts_ns;
    buffer_lease = std::move(other.buffer_lease);
    return *this;
}

DesktopFrame DesktopCaptureSource::capture() {
    auto frame = try_capture(std::chrono::seconds(10));
    if (!frame) throw std::runtime_error("timed out waiting for a captured frame");
    return std::move(*frame);
}

capturer::frame::FramePtr DesktopCaptureSource::capture_frame(std::chrono::milliseconds timeout) {
    auto frame = try_capture(timeout);
    return frame ? to_frame_info(std::move(*frame)) : nullptr;
}

std::shared_ptr<const capturer::frame::IFrameInfo> to_frame_info(DesktopFrame&& frame) {
    using capturer::frame::CpuFrame;
    using capturer::frame::GpuFrame;
    using capturer::frame::GpuHandle;
    using capturer::frame::MemoryKind;

    // Capture sources that cannot report a format deliver 4-byte RGBA pixels.
    const auto format = frame.format == capturer::frame::PixelFormat::Unknown ? capturer::frame::PixelFormat::RGBA8 : frame.format;

    if (frame.has_dma_buf()) {
        GpuHandle handle;
        handle.fds.push_back(frame.dma_buf_fd);
        handle.drm_fourcc = capturer::frame::to_drm_fourcc(format);
        handle.drm_modifier = frame.drm_modifier;
        handle.has_drm_modifier = frame.has_drm_modifier;
        handle.lifetime = std::move(frame.buffer_lease);
        auto planes = capturer::frame::default_planes(format, frame.width, frame.height, frame.stride);
        if (!planes.empty()) {
            planes[0].offset = frame.dma_buf_offset;
        }
        capturer::frame::FrameMetadata metadata;
        metadata.sequence = frame.sequence;
        metadata.pts_ns = frame.pts_ns;
        auto result = std::make_shared<GpuFrame>(frame.width, frame.height, format, MemoryKind::DmaBuf,
                                                 std::move(handle), std::move(planes), metadata);
        frame.dma_buf_fd = -1;
        return result;
    }

    capturer::frame::FrameMetadata metadata;
    metadata.sequence = frame.sequence;
    metadata.pts_ns = frame.pts_ns;
    return std::make_shared<CpuFrame>(frame.width, frame.height, format, std::move(frame.pixels), frame.stride, metadata);
}

}  // namespace capturer::sample
