#include "capturer/sample/desktop_capture.hpp"

#include <xcb/xcb.h>

#include <chrono>
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <unistd.h>

#define CHECK(condition) do { if (!(condition)) { \
    std::cerr << __FILE__ << ':' << __LINE__ << ": CHECK failed: " #condition "\n"; \
    std::exit(1); } } while (false)

using namespace std::chrono_literals;

int main(int argc, char** argv) {
    const std::string mode = argc > 1 ? argv[1] : "";
    if (mode == "--no-damage" || mode == "--no-shm") {
        try {
            capturer::sample::X11DesktopCaptureSource source;
        } catch (const std::runtime_error& error) {
            CHECK(std::string(error.what()).find(mode == "--no-damage" ? "XDamage" : "MIT-SHM") != std::string::npos);
            return 0;
        }
        std::cerr << "Missing X11 extension was not reported\n";
        return 1;
    }

    int screen_number = 0;
    xcb_connection_t* display = xcb_connect(nullptr, &screen_number);
    CHECK(display && !xcb_connection_has_error(display));
    auto screens = xcb_setup_roots_iterator(xcb_get_setup(display));
    for (int i = 0; i < screen_number && screens.rem; ++i) xcb_screen_next(&screens);
    CHECK(screens.rem);
    const auto* screen = screens.data;
    const xcb_window_t root = screen->root;
    const xcb_gcontext_t gc = xcb_generate_id(display);
    auto check = [&](xcb_void_cookie_t cookie) {
        auto* error = xcb_request_check(display, cookie);
        CHECK(!error && !xcb_connection_has_error(display));
        std::free(error);
    };
    check(xcb_create_gc_checked(display, gc, root, 0, nullptr));
    capturer::sample::X11DesktopCaptureSource source;

    if (mode == "--disconnect" || mode == "--disconnect-wait") {
        const char* pid_value = std::getenv("CAPTURER_TEST_XSERVER_PID");
        CHECK(pid_value);
        char* end = nullptr;
        const long pid = std::strtol(pid_value, &end, 10);
        CHECK(*pid_value && !*end && pid > 1);
        if (mode == "--disconnect-wait") {
            CHECK(source.try_capture(0ms));
            while (source.try_capture(10ms)) {}
        }
        std::thread killer([&] {
            if (mode == "--disconnect-wait") std::this_thread::sleep_for(30ms);
            CHECK(kill(static_cast<pid_t>(pid), SIGTERM) == 0);
        });
        if (mode == "--disconnect") {
            killer.join();
            while (!xcb_connection_has_error(display)) {
                auto* reply = xcb_get_input_focus_reply(display, xcb_get_input_focus(display), nullptr);
                std::free(reply);
            }
        }
        bool caught = false;
        try {
            source.try_capture(2s);
        } catch (const std::runtime_error&) {
            caught = true;
        }
        if (killer.joinable()) killer.join();
        CHECK(caught);
        xcb_disconnect(display);
        return 0;
    }

    auto draw_rectangles = [&](std::uint32_t color, bool edge) {
        check(xcb_change_gc_checked(display, gc, XCB_GC_FOREGROUND, &color));
        const xcb_rectangle_t rectangles[] = {{10, 10, 8, 8}, {130, 96, 1, 1}};
        check(xcb_poly_fill_rectangle_checked(display, root, gc, edge ? 2 : 1, rectangles));
    };
    auto first = source.try_capture(0ms);
    CHECK(first);
    if (mode == "--benchmark") {
        CHECK(first->width == 2560 && first->height == 1440);
        const auto start = std::chrono::steady_clock::now();
        constexpr int frames = 90;
        for (int i = 0; i < frames; ++i) {
            draw_rectangles(i % 2 ? 0x0000ff : 0xff0000, false);
            CHECK(source.try_capture(1s));
        }
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        std::cout << "XShm 2560x1440: " << frames / seconds << " frames/s\n";
        check(xcb_free_gc_checked(display, gc));
        xcb_disconnect(display);
        return 0;
    }
    CHECK(first->width == 131 && first->height == 97);

    // Let the initial damage notification drain before testing an unchanged screen.
    while (source.try_capture(10ms)) {}
    const auto idle_start = std::chrono::steady_clock::now();
    CHECK(!source.try_capture(50ms));
    CHECK(std::chrono::steady_clock::now() - idle_start >= 40ms);

    auto alloc_color = [&](std::uint16_t red, std::uint16_t green, std::uint16_t blue) {
        xcb_generic_error_t* error = nullptr;
        auto* reply = xcb_alloc_color_reply(display, xcb_alloc_color(display, screen->default_colormap,
                                                                       red, green, blue), &error);
        CHECK(reply && !error && !xcb_connection_has_error(display));
        const auto pixel = reply->pixel;
        std::free(reply);
        std::free(error);
        return pixel;
    };
    const auto red_color = alloc_color(65535, 0, 0);
    const auto blue_color = alloc_color(0, 0, 65535);
    const auto green_color = alloc_color(0, 65535, 0);
    auto draw = [&](std::uint32_t color) { draw_rectangles(color, true); };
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
        draw(red ? red_color : blue_color);
        auto frame = source.try_capture(500ms);
        CHECK(frame);
        check_pixel(*frame, red);
    }
    // The old fixed 100 ms delay takes over a second for these frames.
    CHECK(std::chrono::steady_clock::now() - rapid_start < 500ms);

    draw(green_color);
    auto green = source.try_capture(500ms);
    CHECK(green);
    for (const std::size_t offset : {10 * green->stride + 10 * 4, 96 * green->stride + 130 * 4}) {
        CHECK(green->pixels[offset] == 0 && green->pixels[offset + 1] == 255 &&
              green->pixels[offset + 2] == 0 && green->pixels[offset + 3] == 255);
    }

    while (source.try_capture(10ms)) {}
    std::thread delayed([&] {
        std::this_thread::sleep_for(20ms);
        draw(red_color);
    });
    auto changed = source.try_capture(500ms);
    delayed.join();
    CHECK(changed);
    check_pixel(*changed, true);

    check(xcb_free_gc_checked(display, gc));
    xcb_disconnect(display);
}
