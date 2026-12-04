#include "capturer/sample/desktop_capture.hpp"

#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <fcntl.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>

#define CHECK(condition) do { if (!(condition)) { \
    std::cerr << __FILE__ << ':' << __LINE__ << ": CHECK failed: " #condition "\n"; \
    std::exit(1); } } while (false)

namespace {

constexpr const char* kSession = "/org/freedesktop/portal/desktop/session/test/session";
constexpr const char* kXml = R"(
<node>
 <interface name="org.freedesktop.portal.ScreenCast">
  <method name="CreateSession"><arg type="a{sv}" direction="in"/><arg type="o" direction="out"/></method>
  <method name="SelectSources"><arg type="o" direction="in"/><arg type="a{sv}" direction="in"/><arg type="o" direction="out"/></method>
  <method name="Start"><arg type="o" direction="in"/><arg type="s" direction="in"/><arg type="a{sv}" direction="in"/><arg type="o" direction="out"/></method>
  <method name="OpenPipeWireRemote"><arg type="o" direction="in"/><arg type="a{sv}" direction="in"/><arg type="h" direction="out"/></method>
  <property name="version" type="u" access="read"/>
  <property name="AvailableCursorModes" type="u" access="read"/>
 </interface>
 <interface name="org.freedesktop.portal.Session">
  <method name="Close"/>
 </interface>
</node>)";

class MockPortal {
public:
    MockPortal() : thread_([this] { serve(); }) {
        std::unique_lock lock(mutex_);
        ready_.wait(lock, [this] { return started_; });
        CHECK(connection_ && loop_);
    }
    ~MockPortal() {
        g_main_loop_quit(loop_);
        g_main_context_wakeup(context_);
        thread_.join();
    }
    void cancel_next() { cancel_ = true; }
    unsigned close_count() const { return close_count_; }
    void close_session() {
        GVariantBuilder empty;
        g_variant_builder_init(&empty, G_VARIANT_TYPE_VARDICT);
        CHECK(g_dbus_connection_emit_signal(connection_, nullptr, kSession, "org.freedesktop.portal.Session",
                                            "Closed", g_variant_new("(@a{sv})", g_variant_builder_end(&empty)), nullptr));
    }
private:
    static GVariant* property(GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar* name,
                              GError**, gpointer) {
        return g_variant_new_uint32(std::string(name) == "version" ? 6 : 1);
    }
    static void method(GDBusConnection* connection, const gchar* sender, const gchar*, const gchar* interface_name,
                       const gchar* name, GVariant* parameters, GDBusMethodInvocation* invocation, gpointer data) {
        auto* self = static_cast<MockPortal*>(data);
        const std::string method_name(name);
        if (std::string(interface_name) == "org.freedesktop.portal.Session") {
            ++self->close_count_;
            g_dbus_method_invocation_return_value(invocation, g_variant_new("()"));
            return;
        }
        if (method_name == "OpenPipeWireRemote") {
            int fds[2];
            CHECK(pipe(fds) == 0);
            GUnixFDList* list = g_unix_fd_list_new();
            const int index = g_unix_fd_list_append(list, fds[0], nullptr);
            close(fds[0]);
            close(fds[1]);
            CHECK(index >= 0);
            g_dbus_method_invocation_return_value_with_unix_fd_list(invocation, g_variant_new("(h)", index), list);
            g_object_unref(list);
            return;
        }
        GVariant* options = g_variant_get_child_value(parameters, method_name == "Start" ? 2 : (method_name == "SelectSources" ? 1 : 0));
        const char* token = nullptr;
        CHECK(g_variant_lookup(options, "handle_token", "&s", &token));
        if (method_name == "SelectSources") {
            guint32 cursor = 0;
            CHECK(g_variant_lookup(options, "cursor_mode", "u", &cursor) && cursor == 1);
        }
        std::string sender_path(sender + 1);
        for (char& ch : sender_path) if (ch == '.') ch = '_';
        const std::string path = "/org/freedesktop/portal/desktop/request/" + sender_path + "/" + token;
        g_variant_unref(options);
        GVariantBuilder results;
        g_variant_builder_init(&results, G_VARIANT_TYPE_VARDICT);
        if (method_name == "CreateSession") {
            g_variant_builder_add(&results, "{sv}", "session_handle", g_variant_new_string(kSession));
        } else if (method_name == "Start") {
            GVariantBuilder streams, properties;
            g_variant_builder_init(&streams, G_VARIANT_TYPE("a(ua{sv})"));
            g_variant_builder_init(&properties, G_VARIANT_TYPE_VARDICT);
            g_variant_builder_add(&properties, "{sv}", "pipewire-serial", g_variant_new_uint64(123456));
            g_variant_builder_add(&streams, "(u@a{sv})", 42u, g_variant_builder_end(&properties));
            g_variant_builder_add(&results, "{sv}", "streams", g_variant_builder_end(&streams));
        }
        const guint32 response = method_name == "SelectSources" && self->cancel_.exchange(false) ? 1 : 0;
        CHECK(g_dbus_connection_emit_signal(connection, nullptr, path.c_str(), "org.freedesktop.portal.Request",
                                            "Response", g_variant_new("(u@a{sv})", response, g_variant_builder_end(&results)), nullptr));
        g_dbus_method_invocation_return_value(invocation, g_variant_new("(o)", path.c_str()));
    }
    void serve() {
        context_ = g_main_context_new();
        g_main_context_push_thread_default(context_);
        GError* error = nullptr;
        connection_ = g_dbus_connection_new_for_address_sync(
            g_getenv("DBUS_SESSION_BUS_ADDRESS"),
            static_cast<GDBusConnectionFlags>(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                              G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION),
            nullptr, nullptr, &error);
        CHECK(connection_ && !error);
        GVariant* name = g_dbus_connection_call_sync(
            connection_, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "RequestName",
            g_variant_new("(su)", "org.freedesktop.portal.Desktop", 0u), G_VARIANT_TYPE("(u)"),
            G_DBUS_CALL_FLAGS_NONE, -1, nullptr, &error);
        CHECK(name && !error);
        g_variant_unref(name);
        GDBusNodeInfo* info = g_dbus_node_info_new_for_xml(kXml, &error);
        CHECK(info && !error);
        static const GDBusInterfaceVTable vtable{method, property, nullptr, {nullptr}};
        const guint registration = g_dbus_connection_register_object(
            connection_, "/org/freedesktop/portal/desktop", info->interfaces[0], &vtable, this, nullptr, &error);
        CHECK(registration && !error);
        const guint session_registration = g_dbus_connection_register_object(
            connection_, kSession, info->interfaces[1], &vtable, this, nullptr, &error);
        CHECK(session_registration && !error);
        loop_ = g_main_loop_new(context_, FALSE);
        {
            std::lock_guard lock(mutex_);
            started_ = true;
        }
        ready_.notify_one();
        g_main_loop_run(loop_);
        g_dbus_connection_unregister_object(connection_, session_registration);
        g_dbus_connection_unregister_object(connection_, registration);
        g_dbus_node_info_unref(info);
        g_main_loop_unref(loop_);
        g_object_unref(connection_);
        g_main_context_pop_thread_default(context_);
        g_main_context_unref(context_);
    }
    std::mutex mutex_;
    std::condition_variable ready_;
    bool started_ = false;
    std::atomic<bool> cancel_{false};
    std::atomic<unsigned> close_count_{0};
    GMainContext* context_ = nullptr;
    GMainLoop* loop_ = nullptr;
    GDBusConnection* connection_ = nullptr;
    std::thread thread_;
};

}  // namespace

int main() {
    MockPortal portal;
    int remote_fd = -1;
    {
        auto config = capturer::sample::open_wayland_portal_capture();
        remote_fd = config.pipewire_fd;
        CHECK(remote_fd >= 0 && fcntl(remote_fd, F_GETFD) >= 0);
        CHECK(config.target_node_id == 42 && config.target_serial == 123456);
        CHECK(config.portal_connection && !config.portal_connection->closed());
        portal.close_session();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!config.portal_connection->closed() && std::chrono::steady_clock::now() < deadline) {
            g_main_context_iteration(nullptr, FALSE);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        CHECK(config.portal_connection->closed());
    }
    CHECK(fcntl(remote_fd, F_GETFD) == -1);
    {
        auto config = capturer::sample::open_wayland_portal_capture();
        CHECK(config.portal_connection && !config.portal_connection->closed());
    }
    const auto close_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (portal.close_count() == 0 && std::chrono::steady_clock::now() < close_deadline) {
        g_main_context_iteration(nullptr, FALSE);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(portal.close_count() == 1);
    portal.cancel_next();
    bool cancelled = false;
    try {
        capturer::sample::open_wayland_portal_capture();
    } catch (const std::runtime_error& error) {
        cancelled = std::string(error.what()).find("cancelled") != std::string::npos;
    }
    CHECK(cancelled);
}
