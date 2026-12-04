#include "capturer/sample/desktop_capture.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdlib>
#include <mutex>
#include <poll.h>
#include <stdexcept>
#include <string>
#include <utility>

#if defined(__SSE2__)
#include <emmintrin.h>
#endif

#include <X11/Xlib.h>
#include <X11/Xlib-xcb.h>
#include <X11/Xutil.h>
#include <X11/extensions/XShm.h>
#include <xcb/damage.h>
#include <sys/ipc.h>
#include <sys/shm.h>

namespace capturer::sample {

namespace {

std::mutex x_error_mutex;
bool shm_attach_error = false;

int on_shm_attach_error(Display*, XErrorEvent*) {
    shm_attach_error = true;
    return 0;
}

std::uint8_t scale_component(unsigned long value, unsigned long mask) {
    if (mask == 0) {
        return 0;
    }

    unsigned long shift = 0;
    while (((mask >> shift) & 1UL) == 0UL) {
        ++shift;
    }

    unsigned long width = 0;
    while (((mask >> (shift + width)) & 1UL) != 0UL) {
        ++width;
    }

    const unsigned long component = (value & mask) >> shift;
    if (width >= 8) {
        return static_cast<std::uint8_t>(component >> (width - 8));
    }

    const unsigned long max_value = (1UL << width) - 1UL;
    if (max_value == 0) {
        return 0;
    }

    return static_cast<std::uint8_t>((component * 255UL) / max_value);
}

}  // namespace

struct X11DesktopCaptureSource::Impl {
    Display* display = nullptr;
    int screen = 0;
    Window root = 0;
    std::string display_name;
    XImage* image = nullptr;
    XShmSegmentInfo segment{};
    bool attached = false;
    xcb_connection_t* xcb = nullptr;
    xcb_damage_damage_t damage = XCB_NONE;
    std::uint8_t damage_event = 0;
    bool first_frame = true;

    explicit Impl(std::string name)
        : display(XOpenDisplay(name.empty() ? nullptr : name.c_str())), display_name(std::move(name)) {
        if (!display) {
            throw std::runtime_error("failed to open X11 display");
        }
        screen = DefaultScreen(display);
        root = RootWindow(display, screen);
        segment.shmid = -1;
        if (!XShmQueryExtension(display)) {
            XCloseDisplay(display);
            display = nullptr;
            throw std::runtime_error("X11 server does not support MIT-SHM");
        }
        try {
            xcb = XGetXCBConnection(display);
            if (!xcb || xcb_connection_has_error(xcb)) throw std::runtime_error("failed to obtain XCB connection");
            XSetEventQueueOwner(display, XCBOwnsEventQueue);
            const xcb_query_extension_reply_t* extension = xcb_get_extension_data(xcb, &xcb_damage_id);
            if (!extension || !extension->present) throw std::runtime_error("X11 server does not support XDamage");
            damage_event = extension->first_event + XCB_DAMAGE_NOTIFY;
            auto* version = xcb_damage_query_version_reply(xcb, xcb_damage_query_version(xcb, 1, 1), nullptr);
            if (!version) throw std::runtime_error("failed to negotiate XDamage version");
            std::free(version);
            const auto id = xcb_generate_id(xcb);
            auto* error = xcb_request_check(
                xcb, xcb_damage_create_checked(xcb, id, static_cast<xcb_drawable_t>(root),
                                               XCB_DAMAGE_REPORT_LEVEL_NON_EMPTY));
            if (error) {
                const int code = error->error_code;
                std::free(error);
                throw std::runtime_error("failed to create XDamage object (X error " + std::to_string(code) + ")");
            }
            damage = id;
            XSelectInput(display, root, StructureNotifyMask);
            XFlush(display);
        } catch (const std::exception&) {
            XCloseDisplay(display);
            display = nullptr;
            throw;
        }
    }

    bool wait_for_damage(std::chrono::milliseconds timeout) {
        const auto deadline = std::chrono::steady_clock::now() + std::max(timeout, std::chrono::milliseconds::zero());
        while (true) {
            bool changed = false;
            while (auto* event = xcb_poll_for_event(xcb)) {
                const auto type = event->response_type & 0x7f;
                if (type == damage_event) {
                    const auto* notification = reinterpret_cast<const xcb_damage_notify_event_t*>(event);
                    changed = changed || notification->damage == damage;
                } else if (type == XCB_CONFIGURE_NOTIFY) {
                    const auto* notification = reinterpret_cast<const xcb_configure_notify_event_t*>(event);
                    changed = changed || notification->window == root;
                } else if (type == 0) {
                    const auto* error = reinterpret_cast<const xcb_generic_error_t*>(event);
                    const int code = error->error_code;
                    std::free(event);
                    throw std::runtime_error("X11 capture received X error " + std::to_string(code));
                }
                std::free(event);
            }
            if (xcb_connection_has_error(xcb)) throw std::runtime_error("X11 connection lost");
            if (changed) return true;
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) return false;
            const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - now).count();
            pollfd descriptor{xcb_get_file_descriptor(xcb), POLLIN, 0};
            const int result = poll(&descriptor, 1, static_cast<int>(std::min<long long>(remaining, INT_MAX)));
            if (result < 0 && errno == EINTR) continue;
            if (result < 0 || (descriptor.revents & (POLLERR | POLLHUP | POLLNVAL))) {
                throw std::runtime_error("failed waiting for X11 damage events");
            }
        }
    }

    void clear_damage() {
        auto* error = xcb_request_check(xcb, xcb_damage_subtract_checked(xcb, damage, XCB_NONE, XCB_NONE));
        if (error) {
            const int code = error->error_code;
            std::free(error);
            throw std::runtime_error("failed to clear XDamage (X error " + std::to_string(code) + ")");
        }
    }

    void release_image() {
        if (attached) {
            XShmDetach(display, &segment);
            XSync(display, False);
            attached = false;
        }
        if (image) {
            image->data = nullptr;
            XDestroyImage(image);
            image = nullptr;
        }
        if (segment.shmaddr && segment.shmaddr != reinterpret_cast<char*>(-1)) {
            shmdt(segment.shmaddr);
        }
        segment.shmaddr = nullptr;
        if (segment.shmid >= 0) shmctl(segment.shmid, IPC_RMID, nullptr);
        segment.shmid = -1;
    }

    void ensure_image(int width, int height) {
        if (image && image->width == width && image->height == height) return;
        release_image();
        image = XShmCreateImage(display, DefaultVisual(display, screen), DefaultDepth(display, screen),
                                ZPixmap, nullptr, &segment, width, height);
        if (!image) throw std::runtime_error("XShmCreateImage failed");
        segment.shmid = shmget(IPC_PRIVATE, static_cast<std::size_t>(image->bytes_per_line) * height, IPC_CREAT | 0600);
        if (segment.shmid < 0) {
            release_image();
            throw std::runtime_error("failed to allocate XShm segment");
        }
        segment.shmaddr = static_cast<char*>(shmat(segment.shmid, nullptr, 0));
        if (segment.shmaddr == reinterpret_cast<char*>(-1)) {
            release_image();
            throw std::runtime_error("failed to map XShm segment");
        }
        image->data = segment.shmaddr;
        segment.readOnly = False;
        {
            std::lock_guard<std::mutex> lock(x_error_mutex);
            XSync(display, False);
            shm_attach_error = false;
            auto previous_handler = XSetErrorHandler(on_shm_attach_error);
            const Status status = XShmAttach(display, &segment);
            XSync(display, False);
            XSetErrorHandler(previous_handler);
            attached = status && !shm_attach_error;
        }
        if (!attached) {
            release_image();
            throw std::runtime_error("X11 server could not attach the MIT-SHM segment");
        }
        if (shmctl(segment.shmid, IPC_RMID, nullptr) != 0) {
            release_image();
            throw std::runtime_error("failed to mark XShm segment for removal");
        }
        segment.shmid = -1;
    }

    ~Impl() {
        release_image();
        if (damage) xcb_damage_destroy(xcb, damage);
        if (display) XCloseDisplay(display);
    }
};

X11DesktopCaptureSource::X11DesktopCaptureSource(std::string display_name)
    : impl_(std::make_unique<Impl>(std::move(display_name))) {}

X11DesktopCaptureSource::~X11DesktopCaptureSource() = default;

std::string X11DesktopCaptureSource::name() const {
    return impl_->display_name.empty() ? "x11-root-window" : impl_->display_name;
}

std::optional<DesktopFrame> X11DesktopCaptureSource::try_capture(std::chrono::milliseconds timeout) {
    auto* impl = impl_.get();
    if (!impl->first_frame && !impl->wait_for_damage(timeout)) return std::nullopt;
    impl->clear_damage();
    XWindowAttributes attributes{};
    if (!XGetWindowAttributes(impl->display, impl->root, &attributes) || attributes.width <= 0 || attributes.height <= 0) {
        throw std::runtime_error("failed to query X11 root window geometry");
    }
    const int width = attributes.width;
    const int height = attributes.height;
    impl->ensure_image(width, height);
    XImage* image = impl->image;
    if (!XShmGetImage(impl->display, impl->root, image, 0, 0, AllPlanes))
        throw std::runtime_error("XShmGetImage failed while capturing the desktop");
    impl->first_frame = false;

    DesktopFrame frame{};
    frame.width = static_cast<std::size_t>(width);
    frame.height = static_cast<std::size_t>(height);
    frame.stride = frame.width * 4;
    frame.storage = FrameStorage::CpuRgba8;
    frame.format = capturer::frame::PixelFormat::RGBA8;
    frame.pixels.resize(frame.stride * frame.height);

    const bool bgra = image->bits_per_pixel == 32 && image->byte_order == LSBFirst &&
                      image->red_mask == 0x00ff0000 && image->green_mask == 0x0000ff00 &&
                      image->blue_mask == 0x000000ff;
    for (std::size_t y = 0; y < frame.height; ++y) {
        const auto* row = reinterpret_cast<const std::uint8_t*>(image->data) + y * image->bytes_per_line;
        std::size_t x = 0;
#if defined(__SSE2__)
        if (bgra) {
            const __m128i red_mask = _mm_set1_epi32(0x00ff0000);
            const __m128i green_mask = _mm_set1_epi32(0x0000ff00);
            const __m128i blue_mask = _mm_set1_epi32(0x000000ff);
            const __m128i alpha = _mm_set1_epi32(-16777216);
            for (; x + 4 <= frame.width; x += 4) {
                const __m128i pixels = _mm_loadu_si128(reinterpret_cast<const __m128i*>(row + x * 4));
                const __m128i red = _mm_srli_epi32(_mm_and_si128(pixels, red_mask), 16);
                const __m128i green = _mm_and_si128(pixels, green_mask);
                const __m128i blue = _mm_slli_epi32(_mm_and_si128(pixels, blue_mask), 16);
                const __m128i rgba = _mm_or_si128(_mm_or_si128(red, green), _mm_or_si128(blue, alpha));
                _mm_storeu_si128(reinterpret_cast<__m128i*>(frame.pixels.data() + y * frame.stride + x * 4), rgba);
            }
        }
#endif
        for (; x < frame.width; ++x) {
            const std::size_t offset = y * frame.stride + x * 4;
            if (bgra) {
                frame.pixels[offset + 0] = row[x * 4 + 2];
                frame.pixels[offset + 1] = row[x * 4 + 1];
                frame.pixels[offset + 2] = row[x * 4 + 0];
            } else {
                const unsigned long pixel = XGetPixel(image, static_cast<int>(x), static_cast<int>(y));
                frame.pixels[offset + 0] = scale_component(pixel, image->red_mask);
                frame.pixels[offset + 1] = scale_component(pixel, image->green_mask);
                frame.pixels[offset + 2] = scale_component(pixel, image->blue_mask);
            }
            frame.pixels[offset + 3] = 255;
        }
    }

    return frame;
}

}  // namespace capturer::sample