#include "capturer/sample/desktop_capture.hpp"
#include "capturer/image_processing/image_processor.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <cstdlib>
#include <iostream>
#include <memory>
#include <utility>

#define CHECK(condition) do { if (!(condition)) { \
    std::cerr << __FILE__ << ':' << __LINE__ << ": CHECK failed: " #condition "\n"; \
    std::exit(1); } } while (false)

class TestSource final : public capturer::sample::DesktopCaptureSource {
public:
    std::string name() const override { return "test"; }
    std::optional<capturer::sample::DesktopFrame> try_capture(std::chrono::milliseconds timeout) override {
        if (timeout.count() == 0) return std::nullopt;
        capturer::sample::DesktopFrame frame;
        frame.width = 3;
        frame.height = 2;
        frame.stride = 12;
        frame.format = capturer::frame::PixelFormat::RGBA8;
        frame.pixels.resize(24);
        return frame;
    }
};

int main() {
    TestSource source;
    CHECK(!source.capture_frame(std::chrono::milliseconds(0)));
    auto cpu = source.capture_frame(std::chrono::milliseconds(1));
    CHECK(cpu && cpu->width() == 3 && cpu->height() == 2 && cpu->is_cpu());

    int fds[2];
    CHECK(pipe(fds) == 0);
    close(fds[1]);
    auto lease = std::make_shared<int>(1);
    {
        capturer::sample::DesktopFrame original;
        original.width = 3;
        original.height = 2;
        original.stride = 12;
        original.format = capturer::frame::PixelFormat::RGBA8;
        original.dma_buf_fd = fds[0];
        original.buffer_lease = lease;
        auto moved = std::move(original);
        CHECK(!original.has_dma_buf() && moved.has_dma_buf());
        auto gpu = capturer::sample::to_frame_info(std::move(moved));
        CHECK(!moved.has_dma_buf() && fcntl(fds[0], F_GETFD) >= 0);
        CHECK(lease.use_count() == 2 && gpu->gpu_handle()->fds[0] == fds[0]);
    }
    CHECK(fcntl(fds[0], F_GETFD) == -1 && lease.use_count() == 1);
#if HAVE_X11
    bool unavailable = false;
    try {
        capturer::sample::X11DesktopCaptureSource invalid("not a valid display");
    } catch (const std::runtime_error&) {
        unavailable = true;
    }
    CHECK(unavailable);
    if (std::getenv("CAPTURER_TEST_X11")) {
        capturer::image_processing::ImageProcessorDispatcher processors;
        processors.add(std::make_unique<capturer::image_processing::CpuTileDifferenceProcessor>(16));
        capturer::capture::CapturePipeline pipeline(
            std::make_unique<capturer::sample::X11DesktopCaptureSource>(), std::move(processors));
        const auto first = pipeline.process_frame();
        CHECK(first.frame->is_cpu() && first.frame->width() > 0 && first.frame->height() > 0);
        CHECK(first.backend == capturer::image_processing::ProcessorBackend::Cpu && !first.result->skipped());
        const auto second = pipeline.try_process_frame(std::chrono::milliseconds(100));
        if (second) CHECK(second->backend == capturer::image_processing::ProcessorBackend::Cpu && !second->result->skipped());
    }
#endif
}
