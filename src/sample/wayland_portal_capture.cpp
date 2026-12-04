#include "capturer/sample/desktop_capture.hpp"

#if HAVE_PIPEWIRE

#include <gio/gio.h>

#include <cstdint>
#include <stdexcept>
#include <string>
#include <memory>
#include <initializer_list>
#include <algorithm>
#include <cstring>
#include <unistd.h>

namespace capturer::sample {

namespace {

constexpr const char* kPortalBus = "org.freedesktop.portal.Desktop";
constexpr const char* kPortalPath = "/org/freedesktop/portal/desktop";
constexpr const char* kScreenCastInterface = "org.freedesktop.portal.ScreenCast";

struct PortalResponse {
    bool complete = false;
    bool timed_out = false;
    std::uint32_t response = 1;
    GVariant* results = nullptr;
    std::string path;
};

class PortalConnection final : public PortalSession {
public:
    explicit PortalConnection(GDBusConnection* connection) : connection_(connection) {}
    ~PortalConnection() override {
        if (subscription_) g_dbus_connection_signal_unsubscribe(connection_, subscription_);
        if (!session_.empty() && !closed_ && !g_dbus_connection_is_closed(connection_)) {
            GError* error = nullptr;
            GVariant* reply = g_dbus_connection_call_sync(
                connection_, kPortalBus, session_.c_str(), "org.freedesktop.portal.Session", "Close",
                nullptr, G_VARIANT_TYPE("()"), G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, &error);
            if (reply) {
                g_variant_unref(reply);
            } else {
                g_warning("closing screen-cast session: %s", error ? error->message : "unknown D-Bus error");
                if (error) g_error_free(error);
            }
        }
        if (remote_fd_ >= 0) close(remote_fd_);
        g_object_unref(connection_);
    }
    void set_session(std::string session) {
        session_ = std::move(session);
        subscription_ = g_dbus_connection_signal_subscribe(
            connection_, kPortalBus, "org.freedesktop.portal.Session", "Closed", session_.c_str(), nullptr,
            G_DBUS_SIGNAL_FLAGS_NONE,
            [](GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar*, GVariant*, gpointer data) {
                static_cast<PortalConnection*>(data)->closed_ = true;
            }, this, nullptr);
    }
    bool closed() const override { return closed_ || g_dbus_connection_is_closed(connection_); }
    void set_remote_fd(int fd) { remote_fd_ = fd; }
private:
    GDBusConnection* connection_;
    std::string session_;
    guint subscription_ = 0;
    bool closed_ = false;
    int remote_fd_ = -1;
};

void throw_gerror(const char* operation, GError* error) {
    const std::string message = error ? error->message : "unknown D-Bus error";
    if (error) {
        g_error_free(error);
    }
    throw std::runtime_error(std::string(operation) + ": " + message);
}

void on_portal_response(
    GDBusConnection*,
    const gchar*,
    const gchar* path,
    const gchar*,
    const gchar*,
    GVariant* parameters,
    gpointer user_data) {
    auto* response = static_cast<PortalResponse*>(user_data);
    if (response->path != path || response->complete) return;
    g_variant_get(parameters, "(u@a{sv})", &response->response, &response->results);
    response->complete = true;
}

GVariant* call_request(
    GDBusConnection* connection,
    const char* method,
    GVariant* parameters,
    const GVariantType* reply_type) {
    PortalResponse response;
    const guint subscription = g_dbus_connection_signal_subscribe(
        connection,
        kPortalBus,
        "org.freedesktop.portal.Request",
        "Response",
        nullptr,
        nullptr,
        G_DBUS_SIGNAL_FLAGS_NONE,
        &on_portal_response,
        &response,
        nullptr);

    GError* error = nullptr;
    GVariant* reply = g_dbus_connection_call_sync(
        connection, kPortalBus, kPortalPath, kScreenCastInterface, method, parameters,
        G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE, -1, nullptr, &error);
    if (!reply) {
        g_dbus_connection_signal_unsubscribe(connection, subscription);
        throw_gerror(method, error);
    }
    const gchar* request_path = nullptr;
    g_variant_get(reply, "(&o)", &request_path);
    response.path = request_path;
    g_variant_unref(reply);
    const guint timer = g_timeout_add_seconds(120, [](gpointer data) -> gboolean {
        static_cast<PortalResponse*>(data)->timed_out = true;
        return G_SOURCE_REMOVE;
    }, &response);
    while (!response.complete && !response.timed_out && !g_dbus_connection_is_closed(connection)) {
        g_main_context_iteration(nullptr, TRUE);
    }
    if (!response.timed_out) g_source_remove(timer);
    g_dbus_connection_signal_unsubscribe(connection, subscription);

    if (!response.complete) {
        g_dbus_connection_call(connection, kPortalBus, response.path.c_str(), "org.freedesktop.portal.Request",
                               "Close", nullptr, nullptr, G_DBUS_CALL_FLAGS_NONE, -1, nullptr, nullptr, nullptr);
        throw std::runtime_error(std::string(method) + ": portal request timed out or D-Bus disconnected");
    }
    if (response.response != 0) {
        if (response.results) {
            g_variant_unref(response.results);
        }
        throw std::runtime_error(std::string(method) + (response.response == 1
            ? ": screen-cast request cancelled" : ": screen-cast request failed"));
    }
    if (reply_type && response.results && !g_variant_is_of_type(response.results, reply_type)) {
        g_variant_unref(response.results);
        throw std::runtime_error(std::string(method) + ": unexpected portal response type");
    }
    return response.results;
}

std::string make_token() {
    gchar* uuid = g_uuid_string_random();
    std::string token = std::string("capturer_") + uuid;
    g_free(uuid);
    std::replace(token.begin(), token.end(), '-', '_');
    return token;
}

GVariant* make_option(const char* name, GVariant* value) {
    return g_variant_new_dict_entry(g_variant_new_string(name), g_variant_new_variant(value));
}

GVariant* make_options(std::initializer_list<GVariant*> entries) {
    return g_variant_new_array(G_VARIANT_TYPE("{sv}"), entries.begin(), entries.size());
}

GVariant* take_result(GVariant* results, const char* name) {
    for (gsize index = 0; index < g_variant_n_children(results); ++index) {
        GVariant* entry = g_variant_get_child_value(results, index);
        GVariant* key = g_variant_get_child_value(entry, 0);
        const bool matches = std::string(g_variant_get_string(key, nullptr)) == name;
        g_variant_unref(key);
        if (matches) {
            GVariant* value = g_variant_get_child_value(entry, 1);
            g_variant_unref(entry);
            if (g_variant_is_of_type(value, G_VARIANT_TYPE_VARIANT)) {
                GVariant* unwrapped = g_variant_get_variant(value);
                g_variant_unref(value);
                return unwrapped;
            }
            return value;
        }
        g_variant_unref(entry);
    }
    return nullptr;
}

guint32 portal_property(GDBusConnection* connection, const char* name) {
    GError* error = nullptr;
    GVariant* reply = g_dbus_connection_call_sync(
        connection, kPortalBus, kPortalPath, "org.freedesktop.DBus.Properties", "Get",
        g_variant_new("(ss)", kScreenCastInterface, name), G_VARIANT_TYPE("(v)"),
        G_DBUS_CALL_FLAGS_NONE, -1, nullptr, &error);
    if (!reply) throw_gerror(name, error);
    GVariant* value = nullptr;
    g_variant_get(reply, "(v)", &value);
    if (!g_variant_is_of_type(value, G_VARIANT_TYPE_UINT32)) {
        g_variant_unref(value);
        g_variant_unref(reply);
        throw std::runtime_error(std::string(name) + ": unexpected portal property type");
    }
    const guint32 result = g_variant_get_uint32(value);
    g_variant_unref(value);
    g_variant_unref(reply);
    return result;
}

}  // namespace

PipeWireDesktopCaptureConfig open_wayland_portal_capture() {
    GError* error = nullptr;
    GDBusConnection* connection = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &error);
    if (!connection) {
        throw_gerror("connect to session D-Bus", error);
    }
    auto portal = std::make_shared<PortalConnection>(connection);

    const std::string session_token = make_token();
    const std::string create_token = make_token();
    GVariant* create_results = call_request(
        connection,
        "CreateSession",
        g_variant_new("(@a{sv})", make_options({
            make_option("handle_token", g_variant_new_string(create_token.c_str())),
            make_option("session_handle_token", g_variant_new_string(session_token.c_str()))})),
        G_VARIANT_TYPE("a{sv}"));

    GVariant* session_value = take_result(create_results, "session_handle");
    if (session_value && g_variant_is_of_type(session_value, G_VARIANT_TYPE_VARIANT)) {
        GVariant* unwrapped = g_variant_get_variant(session_value);
        g_variant_unref(session_value);
        session_value = unwrapped;
    }
    if (!session_value || (!g_variant_is_of_type(session_value, G_VARIANT_TYPE_OBJECT_PATH) &&
                           !g_variant_is_of_type(session_value, G_VARIANT_TYPE_STRING))) {
        g_variant_unref(create_results);
        if (session_value) {
            g_variant_unref(session_value);
        }
        throw std::runtime_error("CreateSession did not return a valid session handle");
    }
    const std::string session(g_variant_get_string(session_value, nullptr));
    portal->set_session(session);
    g_variant_unref(session_value);
    g_variant_unref(create_results);

    const std::string select_token = make_token();
    const guint32 version = portal_property(connection, "version");
    GVariant* select_options = nullptr;
    if (version >= 2) {
        const guint32 cursor_modes = portal_property(connection, "AvailableCursorModes");
        const guint32 cursor_mode = (cursor_modes & 2) ? 2 : ((cursor_modes & 1) ? 1 : 0);
        if (!cursor_mode) throw std::runtime_error("portal offers no supported cursor mode");
        select_options = make_options({
            make_option("types", g_variant_new_uint32(1)),
            make_option("multiple", g_variant_new_boolean(FALSE)),
            make_option("cursor_mode", g_variant_new_uint32(cursor_mode)),
            make_option("handle_token", g_variant_new_string(select_token.c_str()))});
    } else {
        select_options = make_options({
            make_option("types", g_variant_new_uint32(1)),
            make_option("multiple", g_variant_new_boolean(FALSE)),
            make_option("handle_token", g_variant_new_string(select_token.c_str()))});
    }
    GVariant* source_results = call_request(
        connection,
        "SelectSources",
        g_variant_new(
            "(o@a{sv})",
            session.c_str(),
            select_options),
        G_VARIANT_TYPE("a{sv}"));
    g_variant_unref(source_results);

    const std::string start_token = make_token();
    GVariant* start_results = call_request(
        connection,
        "Start",
        g_variant_new("(os@a{sv})", session.c_str(), "", make_options({
            make_option("handle_token", g_variant_new_string(start_token.c_str()))})),
        G_VARIANT_TYPE("a{sv}"));

    GVariant* streams = take_result(start_results, "streams");
    if (!streams || !g_variant_is_of_type(streams, G_VARIANT_TYPE("a(ua{sv})")) ||
        g_variant_n_children(streams) == 0) {
        if (streams) {
            g_variant_unref(streams);
        }
        g_variant_unref(start_results);
        throw std::runtime_error("Start did not return a PipeWire stream");
    }
    GVariant* stream = g_variant_get_child_value(streams, 0);
    guint32 node_id = 0;
    g_variant_get_child(stream, 0, "u", &node_id);
    GVariant* stream_properties = g_variant_get_child_value(stream, 1);
    guint64 serial = 0;
    const bool has_serial = g_variant_lookup(stream_properties, "pipewire-serial", "t", &serial);
    g_variant_unref(stream_properties);
    g_variant_unref(stream);
    g_variant_unref(streams);
    g_variant_unref(start_results);

    GVariant* remote_reply = nullptr;
    GUnixFDList* fd_list = nullptr;
    remote_reply = g_dbus_connection_call_with_unix_fd_list_sync(
        connection,
        kPortalBus,
        kPortalPath,
        kScreenCastInterface,
        "OpenPipeWireRemote",
        g_variant_new("(o@a{sv})", session.c_str(), make_options({})),
        G_VARIANT_TYPE("(h)"),
        G_DBUS_CALL_FLAGS_NONE,
        -1,
        nullptr,
        &fd_list,
        nullptr,
        &error);
    if (!remote_reply) {
        throw_gerror("OpenPipeWireRemote", error);
    }

    gint fd_index = -1;
    g_variant_get(remote_reply, "(h)", &fd_index);
    const gint pipewire_fd = g_unix_fd_list_get(fd_list, fd_index, &error);
    g_variant_unref(remote_reply);
    g_object_unref(fd_list);
    if (pipewire_fd < 0) {
        throw_gerror("read PipeWire remote FD", error);
    }
    portal->set_remote_fd(pipewire_fd);

    PipeWireDesktopCaptureConfig config;
    config.pipewire_fd = pipewire_fd;
    config.target_node_id = node_id;
    if (has_serial) config.target_serial = serial;
    config.portal_connection = std::move(portal);
    return config;
}

}  // namespace capturer::sample

#endif