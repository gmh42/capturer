#include "capturer/image_processing/image_processor.hpp"
#include "capturer/image_processing/vulkan_tile_processor.hpp"
#include "capturer/gpu/vulkan_runtime.hpp"
#include "capturer/sample/desktop_capture.hpp"

#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

int main() {
    try {
        auto runtime = std::make_shared<capturer::gpu::VulkanRuntime>();
        auto capture_source = capturer::sample::make_desktop_capture(
            capturer::sample::CaptureSource::Auto, false, *runtime);

        capturer::image_processing::ImageProcessorDispatcher processor;
        processor.add(std::make_unique<capturer::image_processing::VulkanTileDifferenceProcessor>(runtime, 16));
        processor.add(std::make_unique<capturer::image_processing::CpuTileDifferenceProcessor>(16));

        capturer::capture::CapturePipeline pipeline(std::move(capture_source), std::move(processor));
        std::cout << "capture source: " << pipeline.source_name() << '\n';
        auto first = pipeline.process_frame();
        auto second = pipeline.process_frame();
        std::cout << "frame: " << second.frame->width() << "x" << second.frame->height()
                  << " stride=" << second.frame->stride() << '\n';
        std::cout << "processor: " << second.processor_name
                  << " (memory: " << capturer::frame::to_string(second.frame->memory_kind())
                  << ", format: " << capturer::frame::to_string(second.frame->format()) << ")\n";
        if (second.result->skipped()) {
            throw std::runtime_error("no processor accepts the captured frame");
        } else {
            const auto& diff = second.result->tile_diff();
            std::size_t changed_tiles = 0;
            for (const auto& tile : diff.tiles) {
                if (tile.changed) {
                    ++changed_tiles;
                }
            }
            std::cout << "tiles: " << diff.width << "x" << diff.height << " changed=" << changed_tiles << '/'
                      << diff.tiles.size() << '\n';
        }

        return 0;
    } catch (const std::exception& error) {
        std::cerr << "capturer_sample: " << error.what() << '\n';
        return 1;
    }
}