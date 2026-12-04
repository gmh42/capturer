#include "capturer/sample/desktop_capture.hpp"

#include <cstdlib>
#include <stdexcept>
#include <string>

namespace capturer::sample {

std::unique_ptr<DesktopCaptureSource> make_desktop_capture(
    CaptureSource source, bool cpu_only, capturer::gpu::VulkanRuntime& runtime) {
    if (source == CaptureSource::Auto) {
        const char* session = std::getenv("XDG_SESSION_TYPE");
        if (session && std::string(session) == "wayland") {
            source = CaptureSource::Portal;
        } else if (session && std::string(session) == "x11") {
            source = CaptureSource::X11;
        } else {
            source = std::getenv("WAYLAND_DISPLAY") ? CaptureSource::Portal : CaptureSource::X11;
        }
    }
    if (source == CaptureSource::Portal) {
#if HAVE_PIPEWIRE
        auto config = open_wayland_portal_capture();
#ifdef CAPTURER_HAS_TILE_SHADER
        if (!cpu_only) config.dma_buf_formats = query_dma_buf_formats(runtime);
#endif
        config.allow_dma_buf = !cpu_only && !config.dma_buf_formats.empty();
        return std::make_unique<PipeWireDesktopCaptureSource>(std::move(config));
#else
        throw std::runtime_error("portal capture was not built with PipeWire and GIO support");
#endif
    }
#if HAVE_X11
    return std::make_unique<X11DesktopCaptureSource>();
#else
    (void)cpu_only;
    (void)runtime;
    throw std::runtime_error("X11 capture was not built with MIT-SHM support");
#endif
}

}  // namespace capturer::sample
