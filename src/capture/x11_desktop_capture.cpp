#include "capturer/sample/desktop_capture.hpp"

#include <stdexcept>
#include <chrono>
#include <mutex>
#include <thread>
#include <utility>

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XShm.h>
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
    std::chrono::steady_clock::time_point next_frame{};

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
    const auto now = std::chrono::steady_clock::now();
    if (now < impl->next_frame) {
        if (impl->next_frame - now > timeout) {
            if (timeout.count() > 0) std::this_thread::sleep_for(timeout);
            return std::nullopt;
        }
        std::this_thread::sleep_until(impl->next_frame);
    }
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
    impl->next_frame = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);

    DesktopFrame frame{};
    frame.width = static_cast<std::size_t>(width);
    frame.height = static_cast<std::size_t>(height);
    frame.stride = frame.width * 4;
    frame.storage = FrameStorage::CpuRgba8;
    frame.format = capturer::frame::PixelFormat::RGBA8;
    frame.pixels.resize(frame.stride * frame.height);

    for (std::size_t y = 0; y < frame.height; ++y) {
        for (std::size_t x = 0; x < frame.width; ++x) {
            const unsigned long pixel = XGetPixel(image, static_cast<int>(x), static_cast<int>(y));
            const std::size_t offset = y * frame.stride + x * 4;
            frame.pixels[offset + 0] = scale_component(pixel, image->red_mask);
            frame.pixels[offset + 1] = scale_component(pixel, image->green_mask);
            frame.pixels[offset + 2] = scale_component(pixel, image->blue_mask);
            frame.pixels[offset + 3] = 255;
        }
    }

    return frame;
}

}  // namespace capturer::sample