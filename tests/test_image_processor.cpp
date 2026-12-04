#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <vector>

#include "capturer/frame/frame_info.hpp"
#include "capturer/gpu/vulkan_runtime.hpp"
#include "capturer/image_processing/image_processor.hpp"
#include "capturer/image_processing/tile_difference.hpp"
#include "capturer/image_processing/vulkan_tile_processor.hpp"

#define CHECK(condition)                                                                    \
    do {                                                                                    \
        if (!(condition)) {                                                                 \
            std::cerr << __FILE__ << ':' << __LINE__ << ": CHECK failed: " #condition "\n"; \
            std::exit(1);                                                                   \
        }                                                                                   \
    } while (false)

using namespace capturer::frame;
using namespace capturer::image_processing;

namespace {

CpuFrame make_rgba(std::size_t width, std::size_t height, std::size_t stride = 0) {
    const std::size_t row = stride != 0 ? stride : width * 4;
    return CpuFrame(width, height, PixelFormat::RGBA8, std::vector<std::uint8_t>(row * height, 0), stride);
}

// Non-owning pointer for frames that live on the test's stack.
FramePtr ref(const IFrameInfo& frame) { return FramePtr(std::shared_ptr<void>(), &frame); }

std::shared_ptr<GpuFrame> make_dma_frame() {
    GpuHandle handle;
    handle.fds = {-1};
    return std::make_shared<GpuFrame>(16, 16, PixelFormat::BGRX8, MemoryKind::DmaBuf, handle, default_planes(PixelFormat::BGRX8, 16, 16));
}

void test_tile_difference() {
    std::vector<std::uint8_t> prev(64 * 64), curr(64 * 64);
    for (std::size_t i = 0; i < prev.size(); ++i) {
        prev[i] = static_cast<std::uint8_t>(i % 256);
        curr[i] = static_cast<std::uint8_t>((i + 1) % 256);
    }
    const auto diff = compute_tile_difference(prev, curr, 64, 64, 16);
    CHECK(diff.width == 4 && diff.height == 4 && diff.tiles.size() == 16);
    CHECK(diff.tiles[0].changed && diff.tiles[0].value == 1 && diff.tiles[15].changed);

    const auto same = compute_tile_difference(prev, prev, 64, 64, 16);
    for (const auto& tile : same.tiles) {
        CHECK(!tile.changed);
    }

    // A change that preserves the tile's byte sum must still be detected.
    auto swapped = prev;
    std::swap(swapped[0], swapped[1]);
    CHECK(compute_tile_difference(prev, swapped, 64, 64, 16).tiles[0].changed);
}

void test_cpu_processor_strided_pixels() {
    // 20x20 RGBA with 16-pixel tiles gives 2x2 tiles; rows are padded to 100 bytes.
    CpuTileDifferenceProcessor processor(16);
    auto previous = make_rgba(20, 20, 100);
    auto bytes = std::vector<std::uint8_t>(100 * 20, 0);
    bytes[19 * 100 + 19 * 4 + 3] = 1;  // last pixel, alpha byte: tile (1,1)
    CpuFrame current(20, 20, PixelFormat::RGBA8, bytes, 100);

    CHECK(processor.can_process(current));
    auto result = processor.process(ref(previous), ref(current));
    CHECK(!result->skipped() && result->location() == ResultLocation::Cpu);
    const auto& diff = result->tile_diff();
    CHECK(diff.width == 2 && diff.height == 2);
    CHECK(!diff.tiles[0].changed && !diff.tiles[1].changed && !diff.tiles[2].changed && diff.tiles[3].changed);

    // Padding bytes beyond the visible row must not cause a change.
    bytes[19 * 100 + 99] = 5;
    CpuFrame padded(20, 20, PixelFormat::RGBA8, bytes, 100);
    CHECK(!processor.process(ref(current), ref(padded))->tile_diff().tiles[3].changed);
}

void test_cpu_processor_first_frame_and_mismatch() {
    CpuTileDifferenceProcessor processor(16);
    auto frame = make_rgba(32, 32);
    auto first = processor.process(nullptr, ref(frame));
    for (const auto& tile : first->tile_diff().tiles) {
        CHECK(tile.changed);
    }

    auto other_size = make_rgba(16, 16);
    CHECK(processor.process(ref(other_size), ref(frame))->tile_diff().tiles[0].changed);
}

void test_cpu_processor_yuv_luma() {
    CpuTileDifferenceProcessor processor(8);
    const auto planes = default_planes(PixelFormat::NV12, 16, 16);
    std::vector<std::uint8_t> a(planes[1].offset + planes[1].size, 0);
    auto b = a;
    b[planes[1].offset] = 9;  // chroma only: ignored
    CpuFrame fa(16, 16, PixelFormat::NV12, a), fb(16, 16, PixelFormat::NV12, b);
    auto chroma_only = processor.process(ref(fa), ref(fb));
    for (const auto& tile : chroma_only->tile_diff().tiles) {
        CHECK(!tile.changed);
    }
    b[0] = 3;  // luma
    CpuFrame fc(16, 16, PixelFormat::NV12, b);
    CHECK(processor.process(ref(fa), ref(fc))->tile_diff().tiles[0].changed);
}

void test_cpu_processor_rejects_gpu() {
    CpuTileDifferenceProcessor processor(16);
    auto dma = make_dma_frame();
    CHECK(!processor.can_process(*dma));
    bool threw = false;
    try {
        processor.process(nullptr, dma);
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    CHECK(threw);
}

void test_null_processor() {
    NullImageProcessor processor;
    auto frame = make_rgba(16, 16);
    auto result = processor.process(nullptr, ref(frame));
    CHECK(result->skipped() && result->location() == ResultLocation::None && result->tile_diff().tiles.empty());
}

void test_dispatcher() {
    ImageProcessorDispatcher dispatcher;
    auto runtime = std::make_shared<capturer::gpu::VulkanRuntime>();
    dispatcher.add(std::make_unique<CpuTileDifferenceProcessor>(16));
    dispatcher.add(std::make_unique<VulkanTileDifferenceProcessor>(runtime, 16));

    auto cpu = make_rgba(32, 32);
    auto result = dispatcher.process(nullptr, ref(cpu));
    CHECK(dispatcher.selected_backend() == ProcessorBackend::Cpu && !dispatcher.fell_back() && !result->skipped());

    // The fd is invalid and the CPU processor refuses GPU memory, so this falls through to skip.
    auto dma = make_dma_frame();
    result = dispatcher.process(nullptr, dma);
    CHECK(dispatcher.selected_backend() == ProcessorBackend::None && dispatcher.fell_back() && result->skipped());

    ImageProcessorDispatcher empty;
    CHECK(empty.process(nullptr, ref(cpu))->skipped() && !empty.fell_back());
}

void test_vulkan_processor_gated() {
    auto runtime = std::make_shared<capturer::gpu::VulkanRuntime>();
    VulkanTileDifferenceProcessor processor(runtime, 16);
    auto dma = make_dma_frame();
    CHECK(!processor.can_process(*dma));
}

void test_vulkan_cpu_upload() {
    auto runtime = std::make_shared<capturer::gpu::VulkanRuntime>();
    VulkanTileDifferenceProcessor gpu(runtime, 16);
    CpuTileDifferenceProcessor cpu(16);
    for (auto format : {PixelFormat::RGBA8, PixelFormat::BGRA8, PixelFormat::RGBX8, PixelFormat::BGRX8}) {
        constexpr std::size_t width = 21, height = 19, stride = 96, offset = 8;
        std::vector<std::uint8_t> bytes(offset + stride * height, 0);
        const std::vector<PlaneLayout> planes{{offset, stride, stride * height}};
        auto first = std::make_shared<CpuFrame>(width, height, format, bytes, planes);
        if (!gpu.can_process(*first)) {
            std::cerr << "SKIP: Vulkan CPU frame upload unavailable\n";
            return;
        }
        auto initial = gpu.process(nullptr, first);
        for (const auto& tile : initial->tile_diff().tiles) CHECK(tile.changed);
        bytes[offset + 18 * stride + 20 * 4 + 3] = 7;
        bytes[offset + 95] = 23; // row padding is not a pixel
        auto second = std::make_shared<CpuFrame>(width, height, format, bytes, planes);
        auto expected = cpu.process(first, second);
        auto actual = gpu.process(first, second);
        const auto& want = expected->tile_diff();
        const auto& got = actual->tile_diff();
        CHECK(got.width == 2 && got.height == 2 && got.tiles.size() == want.tiles.size());
        for (std::size_t i = 0; i < got.tiles.size(); ++i) CHECK(got.tiles[i].changed == want.tiles[i].changed);
        CHECK(got.tiles[3].changed && !got.tiles[0].changed);

        auto identical = gpu.process(second, second);
        for (const auto& tile : identical->tile_diff().tiles) CHECK(!tile.changed);
    }
}

}  // namespace

int main() {
    test_tile_difference();
    test_cpu_processor_strided_pixels();
    test_cpu_processor_first_frame_and_mismatch();
    test_cpu_processor_yuv_luma();
    test_cpu_processor_rejects_gpu();
    test_null_processor();
    test_dispatcher();
    test_vulkan_processor_gated();
    test_vulkan_cpu_upload();
    return 0;
}
