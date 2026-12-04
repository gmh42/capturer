#include "capturer/sample/desktop_capture.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdlib>
#include <limits>
#include <memory>
#include <poll.h>
#include <stdexcept>
#include <string>
#include <utility>

#if defined(__SSE2__)
#include <emmintrin.h>
#endif

#include <sys/ipc.h>
#include <sys/shm.h>
#include <xcb/damage.h>
#include <xcb/shm.h>
#include <xcb/xcb_image.h>

namespace capturer::sample {

namespace {

template <typename T>
using XcbReply = std::unique_ptr<T, decltype(&std::free)>;

std::uint8_t scale_component(std::uint32_t value, std::uint32_t mask) {
    if (mask == 0) return 0;
    unsigned int shift = 0;
    while (((mask >> shift) & 1U) == 0U) ++shift;
    const std::uint64_t component_mask = static_cast<std::uint64_t>(mask) >> shift;
    unsigned int width = 0;
    while (((component_mask >> width) & 1U) != 0U) ++width;
    const std::uint64_t component = (value & mask) >> shift;
    if (width >= 8) return static_cast<std::uint8_t>(component >> (width - 8));
    return static_cast<std::uint8_t>((component * 255U) / ((1U << width) - 1U));
}

}  // namespace

struct X11DesktopCaptureSource::Impl {
    std::unique_ptr<xcb_connection_t, decltype(&xcb_disconnect)> connection{nullptr, &xcb_disconnect};
    xcb_connection_t* xcb = nullptr;
    xcb_window_t root = XCB_NONE;
    xcb_visualid_t root_visual = XCB_NONE;
    std::uint8_t depth = 0;
    std::uint8_t bits_per_pixel = 0;
    std::uint8_t scanline_pad = 0;
    std::uint32_t red_mask = 0;
    std::uint32_t green_mask = 0;
    std::uint32_t blue_mask = 0;
    std::string display_name;
    xcb_image_t* image = nullptr;
    int shmid = -1;
    void* shmaddr = nullptr;
    xcb_shm_seg_t shmseg = XCB_NONE;
    bool attached = false;
    xcb_damage_damage_t damage = XCB_NONE;
    std::uint8_t damage_event = 0;
    bool first_frame = true;

    void check_error(xcb_generic_error_t* error, const char* operation) const {
        XcbReply<xcb_generic_error_t> owned_error(error, &std::free);
        if (error) {
            throw std::runtime_error(std::string(operation) + " (X error " +
                                     std::to_string(error->error_code) + ")");
        }
        if (xcb_connection_has_error(xcb)) {
            throw std::runtime_error(std::string(operation) + ": X11 connection lost");
        }
    }

    void check_request(xcb_void_cookie_t cookie, const char* operation) const {
        check_error(xcb_request_check(xcb, cookie), operation);
    }

    template <typename T>
    XcbReply<T> check_reply(T* reply, xcb_generic_error_t* error, const char* operation) const {
        XcbReply<T> owned_reply(reply, &std::free);
        check_error(error, operation);
        if (!reply) throw std::runtime_error(operation);
        return owned_reply;
    }

    explicit Impl(std::string name) : display_name(std::move(name)) {
        int screen_number = 0;
        connection.reset(xcb_connect(display_name.empty() ? nullptr : display_name.c_str(), &screen_number));
        xcb = connection.get();
        if (!xcb || xcb_connection_has_error(xcb)) throw std::runtime_error("failed to open X11 display");
        const xcb_setup_t* setup = xcb_get_setup(xcb);
        auto screens = xcb_setup_roots_iterator(setup);
        for (int i = 0; i < screen_number && screens.rem; ++i) xcb_screen_next(&screens);
        if (!screens.rem) throw std::runtime_error("failed to find X11 screen");
        const xcb_screen_t* screen = screens.data;
        root = screen->root;
        root_visual = screen->root_visual;
        depth = screen->root_depth;

        for (auto depths = xcb_screen_allowed_depths_iterator(screen); depths.rem; xcb_depth_next(&depths)) {
            for (auto visuals = xcb_depth_visuals_iterator(depths.data); visuals.rem; xcb_visualtype_next(&visuals)) {
                if (visuals.data->visual_id == root_visual) {
                    red_mask = visuals.data->red_mask;
                    green_mask = visuals.data->green_mask;
                    blue_mask = visuals.data->blue_mask;
                }
            }
        }
        if (!red_mask || !green_mask || !blue_mask) throw std::runtime_error("unsupported X11 root visual");
        for (auto formats = xcb_setup_pixmap_formats_iterator(setup); formats.rem; xcb_format_next(&formats)) {
            if (formats.data->depth == depth) {
                bits_per_pixel = formats.data->bits_per_pixel;
                scanline_pad = formats.data->scanline_pad;
                break;
            }
        }
        if ((bits_per_pixel != 8 && bits_per_pixel != 16 && bits_per_pixel != 24 && bits_per_pixel != 32) ||
            (scanline_pad != 8 && scanline_pad != 16 && scanline_pad != 32)) {
            throw std::runtime_error("unsupported X11 root image format");
        }

        const auto* shm_extension = xcb_get_extension_data(xcb, &xcb_shm_id);
        check_error(nullptr, "failed to query MIT-SHM");
        if (!shm_extension || !shm_extension->present) throw std::runtime_error("X11 server does not support MIT-SHM");
        xcb_generic_error_t* error = nullptr;
        auto* shm_version = xcb_shm_query_version_reply(xcb, xcb_shm_query_version(xcb), &error);
        check_reply(shm_version, error, "failed to negotiate MIT-SHM version");

        const auto* extension = xcb_get_extension_data(xcb, &xcb_damage_id);
        check_error(nullptr, "failed to query XDamage");
        if (!extension || !extension->present) throw std::runtime_error("X11 server does not support XDamage");
        damage_event = extension->first_event + XCB_DAMAGE_NOTIFY;
        error = nullptr;
        auto* version = xcb_damage_query_version_reply(xcb, xcb_damage_query_version(xcb, 1, 1), &error);
        check_reply(version, error, "failed to negotiate XDamage version");
        const auto id = xcb_generate_id(xcb);
        check_request(xcb_damage_create_checked(xcb, id, root, XCB_DAMAGE_REPORT_LEVEL_NON_EMPTY),
                      "failed to create XDamage object");
        damage = id;
        const std::uint32_t events = XCB_EVENT_MASK_STRUCTURE_NOTIFY;
        check_request(xcb_change_window_attributes_checked(xcb, root, XCB_CW_EVENT_MASK, &events),
                      "failed to select X11 root window events");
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
        check_request(xcb_damage_subtract_checked(xcb, damage, XCB_NONE, XCB_NONE), "failed to clear XDamage");
    }

    void release_image(bool check) {
        xcb_generic_error_t* error = nullptr;
        if (attached && !xcb_connection_has_error(xcb)) {
            error = xcb_request_check(xcb, xcb_shm_detach_checked(xcb, shmseg));
        }
        attached = false;
        if (image) xcb_image_destroy(image);
        image = nullptr;
        const int detach_result = shmaddr ? shmdt(shmaddr) : 0;
        shmaddr = nullptr;
        const int remove_result = shmid >= 0 ? shmctl(shmid, IPC_RMID, nullptr) : 0;
        shmid = -1;
        if (check) {
            check_error(error, "failed to detach X11 MIT-SHM segment");
            if (detach_result != 0 || remove_result != 0) {
                throw std::runtime_error("failed to release X11 MIT-SHM segment");
            }
        } else {
            std::free(error);
        }
    }

    void ensure_image(std::uint16_t width, std::uint16_t height) {
        if (image && image->width == width && image->height == height) return;
        release_image(true);
        const std::uint64_t row_bits = static_cast<std::uint64_t>(width) * bits_per_pixel;
        const std::uint64_t stride = ((row_bits + scanline_pad - 1) / scanline_pad) * (scanline_pad / 8);
        const std::uint64_t size = stride * height;
        if (!size || size > std::numeric_limits<std::uint32_t>::max()) {
            throw std::runtime_error("X11 root image is too large for MIT-SHM");
        }
        try {
            image = xcb_image_create_native(xcb, width, height, XCB_IMAGE_FORMAT_Z_PIXMAP, depth,
                                            nullptr, std::numeric_limits<std::uint32_t>::max(), nullptr);
            if (!image || image->bpp != bits_per_pixel || image->scanline_pad != scanline_pad ||
                image->stride != stride || image->size != size) {
                throw std::runtime_error("failed to create X11 native image layout");
            }
            shmid = shmget(IPC_PRIVATE, static_cast<std::size_t>(size), IPC_CREAT | 0600);
            if (shmid < 0) throw std::runtime_error("failed to allocate X11 MIT-SHM segment");
            shmaddr = shmat(shmid, nullptr, 0);
            if (shmaddr == reinterpret_cast<void*>(-1)) {
                shmaddr = nullptr;
                throw std::runtime_error("failed to map X11 MIT-SHM segment");
            }
            image->data = static_cast<std::uint8_t*>(shmaddr);
            shmseg = xcb_generate_id(xcb);
            check_request(xcb_shm_attach_checked(xcb, shmseg, static_cast<std::uint32_t>(shmid), 0),
                          "X11 server could not attach the MIT-SHM segment");
            attached = true;
            if (shmctl(shmid, IPC_RMID, nullptr) != 0) {
                throw std::runtime_error("failed to mark X11 MIT-SHM segment for removal");
            }
            shmid = -1;
        } catch (const std::exception&) {
            release_image(false);
            throw;
        }
    }

    ~Impl() {
        release_image(false);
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
    xcb_generic_error_t* error = nullptr;
    auto* geometry_reply = xcb_get_geometry_reply(impl->xcb, xcb_get_geometry(impl->xcb, impl->root), &error);
    auto geometry = impl->check_reply(geometry_reply, error, "failed to query X11 root window geometry");
    if (!geometry->width || !geometry->height || geometry->depth != impl->depth) {
        throw std::runtime_error("unsupported X11 root window geometry or depth");
    }
    const auto width = geometry->width;
    const auto height = geometry->height;
    impl->ensure_image(width, height);
    xcb_image_t* image = impl->image;
    error = nullptr;
    const auto cookie = xcb_shm_get_image(impl->xcb, impl->root, 0, 0, width, height, ~0U,
                                          XCB_IMAGE_FORMAT_Z_PIXMAP, impl->shmseg, 0);
    auto* image_reply = xcb_shm_get_image_reply(impl->xcb, cookie, &error);
    auto reply = impl->check_reply(image_reply, error, "failed to capture X11 desktop with MIT-SHM");
    if (reply->depth != impl->depth || reply->visual != impl->root_visual || reply->size != image->size) {
        throw std::runtime_error("X11 MIT-SHM returned an unexpected image layout");
    }
    impl->first_frame = false;

    DesktopFrame frame{};
    frame.width = width;
    frame.height = height;
    frame.stride = frame.width * 4;
    frame.storage = FrameStorage::CpuRgba8;
    frame.format = capturer::frame::PixelFormat::RGBA8;
    frame.pixels.resize(frame.stride * frame.height);

    const bool bgra = image->bpp == 32 && image->byte_order == XCB_IMAGE_ORDER_LSB_FIRST &&
                      impl->red_mask == 0x00ff0000 && impl->green_mask == 0x0000ff00 &&
                      impl->blue_mask == 0x000000ff;
    for (std::size_t y = 0; y < frame.height; ++y) {
        const auto* row = image->data + y * image->stride;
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
                const auto pixel = xcb_image_get_pixel(image, static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y));
                frame.pixels[offset + 0] = scale_component(pixel, impl->red_mask);
                frame.pixels[offset + 1] = scale_component(pixel, impl->green_mask);
                frame.pixels[offset + 2] = scale_component(pixel, impl->blue_mask);
            }
            frame.pixels[offset + 3] = 255;
        }
    }
    return frame;
}

}  // namespace capturer::sample
