#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "capturer/frame/frame_info.hpp"
#include "capturer/capture/pipewire_capture.hpp"

#ifndef HAVE_PIPEWIRE
#define HAVE_PIPEWIRE 0
#endif
#ifndef HAVE_X11
#define HAVE_X11 0
#endif

namespace capturer::gpu {
class VulkanRuntime;
}

namespace capturer::sample {

enum class FrameStorage {
    CpuRgba8,
    DmaBuf,
};

struct DesktopFrame {
    DesktopFrame() = default;
    ~DesktopFrame();
    DesktopFrame(const DesktopFrame&) = delete;
    DesktopFrame& operator=(const DesktopFrame&) = delete;
    DesktopFrame(DesktopFrame&& other) noexcept;
    DesktopFrame& operator=(DesktopFrame&& other) noexcept;

    std::size_t width = 0;
    std::size_t height = 0;
    std::size_t stride = 0;
    FrameStorage storage = FrameStorage::CpuRgba8;
    std::vector<std::uint8_t> pixels;
    int dma_buf_fd = -1;
    capturer::frame::PixelFormat format = capturer::frame::PixelFormat::Unknown;
    // Single-plane dma-buf layout; the modifier is meaningful only when has_drm_modifier is set.
    std::uint32_t dma_buf_offset = 0;
    std::uint64_t drm_modifier = 0;
    bool has_drm_modifier = false;
    // Producer sequence number and presentation time (ns) from the PipeWire header meta.
    bool has_header = false;
    std::uint64_t sequence = 0;
    std::int64_t pts_ns = 0;
    // Reserves the producer's buffer while a dma-buf frame is in use. Moved into the GpuFrame by to_frame_info();
    // releasing the last reference returns the buffer to the compositor. Null for frames copied to CPU memory.
    std::shared_ptr<void> buffer_lease;

    bool has_dma_buf() const { return dma_buf_fd >= 0; }
};

// Converts a captured frame into the platform-neutral description. A dma-buf frame hands its fd to the result,
// which closes it; the DesktopFrame's fd is cleared.
std::shared_ptr<const capturer::frame::IFrameInfo> to_frame_info(DesktopFrame&& frame);

class DesktopCaptureSource : public capturer::capture::CaptureBackend {
public:
    virtual ~DesktopCaptureSource() = default;
    virtual std::string name() const = 0;
    virtual std::optional<DesktopFrame> try_capture(std::chrono::milliseconds timeout) = 0;
    DesktopFrame capture();
    capturer::frame::FramePtr capture_frame(std::chrono::milliseconds timeout) final;
};

class X11DesktopCaptureSource final : public DesktopCaptureSource {
public:
    explicit X11DesktopCaptureSource(std::string display_name = {});
    ~X11DesktopCaptureSource() override;

    std::string name() const override;
    std::optional<DesktopFrame> try_capture(std::chrono::milliseconds timeout) override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

enum class CaptureSource { Auto, X11, Portal };

// CPU-only mode disables dma-buf negotiation; otherwise the available Vulkan formats are offered.
std::unique_ptr<DesktopCaptureSource> make_desktop_capture(
    CaptureSource source, bool cpu_only, capturer::gpu::VulkanRuntime& runtime);

#if HAVE_PIPEWIRE

// Modifiers a consumer can import for one pixel format.
struct DmaBufFormat {
    capturer::frame::PixelFormat format = capturer::frame::PixelFormat::Unknown;
    std::vector<std::uint64_t> modifiers;
};

class PortalSession {
public:
    virtual ~PortalSession() = default;
    virtual bool closed() const = 0;
};

struct PipeWireDesktopCaptureConfig {
    std::string stream_name = "capturer-pipewire";
    int pipewire_fd = -1;
    std::uint32_t target_node_id = 0xffffffffu;
    std::optional<std::uint64_t> target_serial;
    std::shared_ptr<PortalSession> portal_connection;
    std::size_t width = 1920;
    std::size_t height = 1080;
    bool allow_dma_buf = true;
    // Formats and modifiers offered for dma-buf capture. Drivers such as NVIDIA's only allocate with explicit
    // tiled modifiers, so offer what the consumer's GPU can import. Empty offers LINEAR and implicit modifiers.
    std::vector<DmaBufFormat> dma_buf_formats;
};

class PipeWireDesktopCaptureSource final : public DesktopCaptureSource {
public:
    explicit PipeWireDesktopCaptureSource(PipeWireDesktopCaptureConfig config = {});
    ~PipeWireDesktopCaptureSource() override;

    std::string name() const override;
    std::optional<DesktopFrame> try_capture(std::chrono::milliseconds timeout) override;
    // Producer frame-rate ceiling from format negotiation (0 until negotiated).
    double negotiated_max_framerate() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

PipeWireDesktopCaptureConfig open_wayland_portal_capture();

// The dma-buf formats and modifiers the runtime's device can import as sampled images.
// Initializes the runtime; empty when the device cannot import dma-bufs.
std::vector<DmaBufFormat> query_dma_buf_formats(capturer::gpu::VulkanRuntime& runtime);

#endif

}  // namespace capturer::sample