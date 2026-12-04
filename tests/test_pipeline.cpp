#include <cstdlib>
#include <iostream>
#include <memory>
#include <vector>

#include "capturer/capture/pipewire_capture.hpp"
#include "capturer/image_processing/image_processor.hpp"

#define CHECK(condition)                                                                    \
    do {                                                                                    \
        if (!(condition)) {                                                                 \
            std::cerr << __FILE__ << ':' << __LINE__ << ": CHECK failed: " #condition "\n"; \
            std::exit(1);                                                                   \
        }                                                                                   \
    } while (false)

class TestCapture : public capturer::capture::CaptureBackend {
public:
    std::string name() const override { return "test"; }
    capturer::frame::FramePtr capture_frame(std::chrono::milliseconds) override {
        if (timeout_) { timeout_ = false; return nullptr; }
        std::vector<std::uint8_t> bytes(40 * 36 * 4, static_cast<std::uint8_t>(count_++));
        return std::make_shared<capturer::frame::CpuFrame>(
            40, 36, capturer::frame::PixelFormat::RGBA8, std::move(bytes), 40 * 4);
    }
private:
    bool timeout_ = true;
    int count_ = 0;
};

int main() {
    using namespace capturer::image_processing;

    auto backend = std::make_unique<TestCapture>();
    ImageProcessorDispatcher dispatcher;
    dispatcher.add(std::make_unique<CpuTileDifferenceProcessor>(16));
    capturer::capture::CapturePipeline pipeline(std::move(backend), std::move(dispatcher));

    CHECK(!pipeline.try_process_frame(std::chrono::milliseconds(0)));
    auto first = pipeline.process_frame();
    CHECK(first.processor_name == "cpu-tile-difference");
    CHECK(first.backend == ProcessorBackend::Cpu);
    CHECK(first.frame->is_cpu() && first.frame->width() == 40 && first.frame->height() == 36);
    CHECK(first.frame->format() == capturer::frame::PixelFormat::RGBA8 && first.frame->stride() == 160);
    const auto& first_diff = first.result->tile_diff();
    CHECK(first_diff.width == 3 && first_diff.height == 3 && first_diff.tiles.size() == 9);
    for (const auto& tile : first_diff.tiles) {
        CHECK(tile.changed);  // nothing to compare the first frame with
    }

    auto second = pipeline.process_frame();
    CHECK(second.result->tile_diff().tiles.size() == 9);
    CHECK(second.result->tile_diff().tiles[0].changed);
    return 0;
}
