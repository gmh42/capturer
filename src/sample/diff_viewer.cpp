#include "capturer/gpu/vulkan_runtime.hpp"
#include "capturer/image_processing/image_processor.hpp"
#include "capturer/image_processing/vulkan_tile_processor.hpp"
#include "capturer/sample/desktop_capture.hpp"
#include "diff_viewer_fps.hpp"
#include "diff_viewer_render.hpp"

#include <SDL.h>

#include <chrono>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>

namespace {

using namespace capturer;
constexpr std::size_t kTileSize = 16;

enum class Backend { Auto, Cpu, Vulkan };

struct Options {
    Backend backend = Backend::Auto;
    sample::CaptureSource source = sample::CaptureSource::Auto;
};

Options parse_options(int argc, char** argv) {
    Options options;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--help") {
            std::cout << "Usage: capturer_diff_viewer [--backend=auto|cpu|vulkan] [--source=auto|x11|portal]\n"
                         "Close the window or press Escape to exit.\n";
            std::exit(0);
        } else if (arg == "--backend=auto") options.backend = Backend::Auto;
        else if (arg == "--backend=cpu") options.backend = Backend::Cpu;
        else if (arg == "--backend=vulkan") options.backend = Backend::Vulkan;
        else if (arg == "--source=auto") options.source = sample::CaptureSource::Auto;
        else if (arg == "--source=x11") options.source = sample::CaptureSource::X11;
        else if (arg == "--source=wayland" || arg == "--source=portal") options.source = sample::CaptureSource::Portal;
        else throw std::invalid_argument("unknown option: " + arg + " (use --help)");
    }
    return options;
}

struct Sdl {
    Sdl() {
        if (SDL_Init(SDL_INIT_VIDEO) != 0) {
            throw std::runtime_error(std::string("SDL initialization failed: ") + SDL_GetError());
        }
    }
    ~Sdl() { SDL_Quit(); }
};

using Window = std::unique_ptr<SDL_Window, decltype(&SDL_DestroyWindow)>;
using Renderer = std::unique_ptr<SDL_Renderer, decltype(&SDL_DestroyRenderer)>;

void run(const Options& options) {
    auto runtime = std::make_shared<gpu::VulkanRuntime>();
    auto source = sample::make_desktop_capture(options.source, options.backend == Backend::Cpu, *runtime);
    image_processing::ImageProcessorDispatcher processor;
    if (options.backend != Backend::Cpu) {
        processor.add(std::make_unique<image_processing::VulkanTileDifferenceProcessor>(runtime, kTileSize));
    }
    if (options.backend != Backend::Vulkan) {
        processor.add(std::make_unique<image_processing::CpuTileDifferenceProcessor>(kTileSize));
    }
    capture::CapturePipeline pipeline(std::move(source), std::move(processor));

    Sdl sdl;
    std::string window_title = "Tile differencer - 0.0 FPS";
    Window window(SDL_CreateWindow(window_title.c_str(), SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
                                   320, 200, SDL_WINDOW_SHOWN), SDL_DestroyWindow);
    if (!window) throw std::runtime_error(std::string("creating window: ") + SDL_GetError());
    Renderer renderer(SDL_CreateRenderer(window.get(), -1, SDL_RENDERER_SOFTWARE), SDL_DestroyRenderer);
    if (!renderer) throw std::runtime_error(std::string("creating renderer: ") + SDL_GetError());

    std::optional<image_processing::TileDiff> displayed;
    std::string last_processor;
    sample::ViewerFpsCounter fps(sample::ViewerFpsCounter::Clock::now());
    bool running = true;
    while (running) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_QUIT || (event.type == SDL_KEYDOWN && event.key.keysym.sym == SDLK_ESCAPE)) {
                running = false;
            } else if (event.type == SDL_WINDOWEVENT && event.window.event == SDL_WINDOWEVENT_EXPOSED && displayed) {
                sample::render_tile_diff(renderer.get(), *displayed);
            }
        }
        if (!running) break;

        auto captured = pipeline.try_process_frame(std::chrono::milliseconds(25));
        if (captured) {
            auto& current = captured->frame;
            auto& result = captured->result;
            if (result->skipped()) {
                throw std::runtime_error("no requested processor accepts captured " +
                                         std::string(frame::to_string(current->memory_kind())) + " / " +
                                         frame::to_string(current->format()) +
                                         " frames; try --backend=cpu or a compatible portal source");
            }
            if (last_processor != captured->processor_name) {
                last_processor = captured->processor_name;
                std::cout << "processor: " << last_processor << " ("
                          << frame::to_string(current->memory_kind()) << ", "
                          << frame::to_string(current->format()) << ")" << std::endl;
            }
            const auto& diff = result->tile_diff();
            const auto max_dimension = static_cast<std::size_t>(std::numeric_limits<int>::max() / sample::kTileMarkerSize);
            if (diff.width == 0 || diff.height == 0 || diff.width > max_dimension || diff.height > max_dimension) {
                throw std::runtime_error("tile grid dimensions cannot be displayed");
            }
            if (!displayed || displayed->width != diff.width || displayed->height != diff.height) {
                SDL_SetWindowSize(window.get(), static_cast<int>(diff.width * sample::kTileMarkerSize),
                                  static_cast<int>(diff.height * sample::kTileMarkerSize));
            }
            sample::render_tile_diff(renderer.get(), diff);
            displayed = diff;
        }
        if (const auto rate = fps.update(sample::ViewerFpsCounter::Clock::now(), captured.has_value())) {
            std::ostringstream title;
            title << "Tile differencer - " << std::fixed << std::setprecision(1) << *rate << " FPS";
            auto updated_title = title.str();
            if (updated_title != window_title) {
                window_title = std::move(updated_title);
                SDL_SetWindowTitle(window.get(), window_title.c_str());
            }
        }
    }
}

}  // namespace

int main(int argc, char** argv) {
    try {
        run(parse_options(argc, argv));
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "capturer_diff_viewer: " << error.what() << '\n';
        return 1;
    }
}
