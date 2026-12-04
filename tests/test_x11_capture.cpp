#include "capturer/sample/desktop_capture.hpp"

#include <X11/Xlib.h>

#include <chrono>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>

#define CHECK(condition) do { if (!(condition)) { \
    std::cerr << __FILE__ << ':' << __LINE__ << ": CHECK failed: " #condition "\n"; \
    std::exit(1); } } while (false)

using namespace std::chrono_literals;

int main(int argc, char** argv) {
    CHECK(XInitThreads());
    if (argc > 1 && std::string(argv[1]) == "--no-damage") {
        try {
            capturer::sample::X11DesktopCaptureSource source;
        } catch (const std::runtime_error& error) {
            CHECK(std::string(error.what()).find("XDamage") != std::string::npos);
            return 0;
        }
        std::cerr << "XDamage absence was not reported\n";
        return 1;
    }

    Display* display = XOpenDisplay(nullptr);
    CHECK(display);
    const Window root = DefaultRootWindow(display);
    GC gc = XCreateGC(display, root, 0, nullptr);
    CHECK(gc);
    capturer::sample::X11DesktopCaptureSource source;
    auto first = source.try_capture(0ms);
    CHECK(first);
    if (argc > 1 && std::string(argv[1]) == "--benchmark") {
        CHECK(first->width == 2560 && first->height == 1440);
        const auto start = std::chrono::steady_clock::now();
        constexpr int frames = 90;
        for (int i = 0; i < frames; ++i) {
            XSetForeground(display, gc, i % 2 ? 0x0000ff : 0xff0000);
            XFillRectangle(display, root, gc, 10, 10, 8, 8);
            XSync(display, False);
            CHECK(source.try_capture(1s));
        }
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        std::cout << "XShm 2560x1440: " << frames / seconds << " frames/s\n";
        XFreeGC(display, gc);
        XCloseDisplay(display);
        return 0;
    }
    CHECK(first->width == 131 && first->height == 97);

    // Let the initial damage notification drain before testing an unchanged screen.
    while (source.try_capture(10ms)) {}
    const auto idle_start = std::chrono::steady_clock::now();
    CHECK(!source.try_capture(50ms));
    CHECK(std::chrono::steady_clock::now() - idle_start >= 40ms);

    XColor red_color{};
    red_color.red = 65535;
    XColor blue_color{};
    blue_color.blue = 65535;
    XColor green_color{};
    green_color.green = 65535;
    CHECK(XAllocColor(display, DefaultColormap(display, DefaultScreen(display)), &red_color));
    CHECK(XAllocColor(display, DefaultColormap(display, DefaultScreen(display)), &blue_color));
    CHECK(XAllocColor(display, DefaultColormap(display, DefaultScreen(display)), &green_color));
    auto draw = [&](unsigned long color) {
        XSetForeground(display, gc, color);
        XFillRectangle(display, root, gc, 10, 10, 8, 8);
        XFillRectangle(display, root, gc, 130, 96, 1, 1);
        XSync(display, False);
    };
    auto check_pixel = [](const capturer::sample::DesktopFrame& frame, bool red) {
        CHECK(frame.format == capturer::frame::PixelFormat::RGBA8);
        for (const std::size_t offset : {10 * frame.stride + 10 * 4, 96 * frame.stride + 130 * 4}) {
            CHECK(frame.pixels[offset] == (red ? 255 : 0));
            CHECK(frame.pixels[offset + 1] == 0);
            CHECK(frame.pixels[offset + 2] == (red ? 0 : 255));
            CHECK(frame.pixels[offset + 3] == 255);
        }
    };

    const auto rapid_start = std::chrono::steady_clock::now();
    for (int i = 0; i < 12; ++i) {
        const bool red = i % 2 == 0;
        draw(red ? red_color.pixel : blue_color.pixel);
        auto frame = source.try_capture(500ms);
        CHECK(frame);
        check_pixel(*frame, red);
    }
    // The old fixed 100 ms delay takes over a second for these frames.
    CHECK(std::chrono::steady_clock::now() - rapid_start < 500ms);

    draw(green_color.pixel);
    auto green = source.try_capture(500ms);
    CHECK(green);
    for (const std::size_t offset : {10 * green->stride + 10 * 4, 96 * green->stride + 130 * 4}) {
        CHECK(green->pixels[offset] == 0 && green->pixels[offset + 1] == 255 &&
              green->pixels[offset + 2] == 0 && green->pixels[offset + 3] == 255);
    }

    while (source.try_capture(10ms)) {}
    std::thread delayed([&] {
        std::this_thread::sleep_for(20ms);
        draw(red_color.pixel);
    });
    auto changed = source.try_capture(500ms);
    delayed.join();
    CHECK(changed);
    check_pixel(*changed, true);

    XFreeGC(display, gc);
    XCloseDisplay(display);
}
