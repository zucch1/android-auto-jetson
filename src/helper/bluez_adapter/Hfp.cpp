// SPDX-License-Identifier: GPL-3.0-or-later
#include "Platform.hpp"
#include <gio/gunixfdlist.h>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace aa::helper {
bool BluezBackend::Impl::register_profiles() {
    struct Profile { const char* path; const char* uuid; const char* name; guint16 channel; bool& active; };
    // A26 (HFP AG) reaches WirePlumber's Hands-Free unit on scn 7 before the separate AA bootstrap on scn 8.
    const Profile profiles[]{{kProfilePath, kAaUuid, "Android Auto", 8, registered}};
    std::vector<const Profile*> added;
    const auto unregister = [&](const char* path) {
        if (!bus || owner.empty()) return false;
        GError* error = nullptr;
        auto* reply = g_dbus_connection_call_sync(bus, owner.c_str(), "/org/bluez",
            "org.bluez.ProfileManager1", "UnregisterProfile", g_variant_new("(o)", path),
            nullptr, G_DBUS_CALL_FLAGS_NO_AUTO_START, 150, nullptr, &error);
        if (!reply) {
            bool absent = false;
            if (error && g_dbus_error_is_remote_error(error)) {
                if (auto* remote = g_dbus_error_get_remote_error(error)) {
                    absent = std::string_view{remote} == "org.bluez.Error.DoesNotExist";
                    g_free(remote);
                }
            }
            g_clear_error(&error);
            return absent;
        }
        g_variant_unref(reply);
        return true;
    };
    for (const auto& profile : profiles) {
        if (profile.active) continue;
        GVariantBuilder options;
        g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add(&options, "{sv}", "Name", g_variant_new_string(profile.name));
        g_variant_builder_add(&options, "{sv}", "Role", g_variant_new_string("server"));
        g_variant_builder_add(&options, "{sv}", "Channel", g_variant_new_uint16(profile.channel));
        g_variant_builder_add(&options, "{sv}", "RequireAuthentication", g_variant_new_boolean(TRUE));
        g_variant_builder_add(&options, "{sv}", "RequireAuthorization", g_variant_new_boolean(TRUE));
        g_variant_builder_add(&options, "{sv}", "AutoConnect", g_variant_new_boolean(FALSE));
        // Mark ambiguous before sending: if RegisterProfile times out after BlueZ applied it
        // and rollback also fails/times out, the hold stays unproven until UnregisterProfile
        // succeeds or returns DoesNotExist (or confirmed BlueZ owner loss).
        profile_unknown = true;
        auto* reply = call("/org/bluez", "org.bluez.ProfileManager1", "RegisterProfile",
            g_variant_new("(os@a{sv})", profile.path, profile.uuid, g_variant_builder_end(&options)));
        if (!reply) {
            if (unregister(profile.path)) profile_unknown = false;
            for (const auto* previous : added) {
                if (unregister(previous->path)) previous->active = false;
            }
            return false;
        }
        g_variant_unref(reply);
        profile.active = true;
        profile_unknown = false;
        added.push_back(&profile);
    }
    return true;
}
bool BluezBackend::Impl::unregister_profiles() {
    if (!registered && !profile_unknown) return true;
    if (!bus || owner.empty()) return false;
    GError* error = nullptr;
    auto* reply = g_dbus_connection_call_sync(bus, owner.c_str(), "/org/bluez",
        "org.bluez.ProfileManager1", "UnregisterProfile", g_variant_new("(o)", kProfilePath),
        nullptr, G_DBUS_CALL_FLAGS_NO_AUTO_START, 150, nullptr, &error);
    if (!reply) {
        bool absent = false;
        if (error && g_dbus_error_is_remote_error(error)) {
            if (auto* remote = g_dbus_error_get_remote_error(error)) {
                absent = std::string_view{remote} == "org.bluez.Error.DoesNotExist";
                g_free(remote);
            }
        }
        g_clear_error(&error);
        if (absent) {
            registered = false;
            profile_unknown = false;
            return true;
        }
        return false;
    }
    g_variant_unref(reply);
    registered = false;
    profile_unknown = false;
    return true;
}
int BluezBackend::Impl::socket_fd(GDBusMethodInvocation* invocation) {
    gint index{};
    g_variant_get_child(g_dbus_method_invocation_get_parameters(invocation), 1, "h", &index);
    auto* list = g_dbus_message_get_unix_fd_list(g_dbus_method_invocation_get_message(invocation));
    if (!list || index < 0 || index >= g_unix_fd_list_get_length(list)) return -1;
    GError* error = nullptr;
    const int fd = g_unix_fd_list_get(list, index, &error);
    g_clear_error(&error);
    if (fd < 0) return -1;
    struct stat info{};
    if (::fstat(fd, &info) != 0 || !S_ISSOCK(info.st_mode)) { ::close(fd); return -1; }
    return fd;
}
}
