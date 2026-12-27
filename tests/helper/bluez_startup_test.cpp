// SPDX-License-Identifier: GPL-3.0-or-later
#include "../../src/helper/bluez_adapter/Startup.hpp"
#include <aa/helper/BluezBackend.hpp>
#include <gtest/gtest.h>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace {
enum class Overdue { none, acquisition, initialization };
enum class OwnerMode { passthrough, fake_owner, timeout, absent };
thread_local Overdue overdue = Overdue::none;
thread_local OwnerMode owner_mode = OwnerMode::passthrough;
thread_local std::string fake_owner_name;
thread_local bool intercept_bluez = false;
thread_local bool fail_register_timeout = false;
thread_local bool register_already_exists = false;
thread_local bool fail_unregister_timeout = false;
thread_local unsigned register_calls{}, unregister_calls{};
thread_local gint64 clock_offset{};
thread_local unsigned initialized{}, closed{}, sockets_created{}, sockets_destroyed{};
}
extern "C" {
gint64 real_get_monotonic_time() asm("__real_g_get_monotonic_time");
GIOStream* real_address_get_stream_finish(GAsyncResult*, gchar**, GError**) asm("__real_g_dbus_address_get_stream_finish");
GDBusConnection* real_connection_new_finish(GAsyncResult*, GError**) asm("__real_g_dbus_connection_new_finish");
gboolean real_connection_close_finish(GDBusConnection*, GAsyncResult*, GError**) asm("__real_g_dbus_connection_close_finish");
GSocket* real_socket_new_from_fd(gint, GError**) asm("__real_g_socket_new_from_fd");
GVariant* real_call_sync(GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar*,
    GVariant*, const GVariantType*, GDBusCallFlags, gint, GCancellable*, GError**) asm("__real_g_dbus_connection_call_sync");
gint64 wrap_get_monotonic_time() asm("__wrap_g_get_monotonic_time");
GIOStream* wrap_address_get_stream_finish(GAsyncResult*, gchar**, GError**) asm("__wrap_g_dbus_address_get_stream_finish");
GDBusConnection* wrap_connection_new_finish(GAsyncResult*, GError**) asm("__wrap_g_dbus_connection_new_finish");
gboolean wrap_connection_close_finish(GDBusConnection*, GAsyncResult*, GError**) asm("__wrap_g_dbus_connection_close_finish");
GSocket* wrap_socket_new_from_fd(gint, GError**) asm("__wrap_g_socket_new_from_fd");
GVariant* wrap_call_sync(GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar*,
    GVariant*, const GVariantType*, GDBusCallFlags, gint, GCancellable*, GError**) asm("__wrap_g_dbus_connection_call_sync");

gint64 wrap_get_monotonic_time() {
    return real_get_monotonic_time() + clock_offset;
}
GIOStream* wrap_address_get_stream_finish(GAsyncResult* result, gchar** guid, GError** error) {
    auto* stream = real_address_get_stream_finish(result, guid, error);
    switch (overdue) {
    case Overdue::acquisition: clock_offset = G_TIME_SPAN_SECOND; break;
    case Overdue::none: case Overdue::initialization: break;
    }
    return stream;
}
GDBusConnection* wrap_connection_new_finish(GAsyncResult* result, GError** error) {
    auto* bus = real_connection_new_finish(result, error);
    ++initialized;
    // The real bus has completed Hello, but its completion beats an overdue timer.
    switch (overdue) {
    case Overdue::initialization: clock_offset = G_TIME_SPAN_SECOND; break;
    case Overdue::none: case Overdue::acquisition: break;
    }
    return bus;
}
gboolean wrap_connection_close_finish(GDBusConnection* bus, GAsyncResult* result, GError** error) {
    const auto success = real_connection_close_finish(bus, result, error);
    ++closed;
    return success;
}
GSocket* wrap_socket_new_from_fd(gint fd, GError** error) {
    auto* socket = real_socket_new_from_fd(fd, error);
    if (socket) {
        ++sockets_created;
        g_object_weak_ref(G_OBJECT(socket), [](gpointer, GObject*) { ++sockets_destroyed; }, nullptr);
    }
    return socket;
}
GVariant* wrap_call_sync(GDBusConnection* connection, const gchar* bus_name, const gchar* object_path,
                         const gchar* interface_name, const gchar* method_name, GVariant* parameters,
                         const GVariantType* reply_type, GDBusCallFlags flags, gint timeout_msec,
                         GCancellable* cancellable, GError** error) {
    const auto consume = [&] {
        if (parameters) { g_variant_ref_sink(parameters); g_variant_unref(parameters); }
    };
    if (owner_mode != OwnerMode::passthrough && bus_name && method_name &&
        std::string_view{bus_name} == "org.freedesktop.DBus" &&
        std::string_view{method_name} == "GetNameOwner") {
        consume();
        switch (owner_mode) {
        case OwnerMode::fake_owner:
            return g_variant_new("(s)", fake_owner_name.c_str());
        case OwnerMode::timeout:
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT, "Timeout was reached");
            return nullptr;
        case OwnerMode::absent:
            if (error) {
                *error = g_dbus_error_new_for_dbus_error(
                    "org.freedesktop.DBus.Error.NameHasNoOwner", "Could not get owner of name 'org.bluez'");
            }
            return nullptr;
        case OwnerMode::passthrough:
            break;
        }
    }
    if (intercept_bluez && interface_name && method_name) {
        if (std::string_view{interface_name} == "org.freedesktop.DBus.ObjectManager" &&
            std::string_view{method_name} == "GetManagedObjects") {
            consume();
            GVariantBuilder objects, ifaces, props;
            g_variant_builder_init(&props, G_VARIANT_TYPE("a{sv}"));
            g_variant_builder_add(&props, "{sv}", "Address", g_variant_new_string("AA:BB:CC:DD:EE:01"));
            g_variant_builder_init(&ifaces, G_VARIANT_TYPE("a{sa{sv}}"));
            g_variant_builder_add(&ifaces, "{s@a{sv}}", "org.bluez.Adapter1", g_variant_builder_end(&props));
            g_variant_builder_init(&objects, G_VARIANT_TYPE("a{oa{sa{sv}}}"));
            g_variant_builder_add(&objects, "{o@a{sa{sv}}}", "/org/bluez/hci0", g_variant_builder_end(&ifaces));
            return g_variant_new("(@a{oa{sa{sv}}})", g_variant_builder_end(&objects));
        }
        if (std::string_view{interface_name} == "org.bluez.ProfileManager1" &&
            std::string_view{method_name} == "RegisterProfile") {
            ++register_calls;
            consume();
            if (fail_register_timeout) {
                g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT, "Timeout was reached");
                return nullptr;
            }
            if (register_already_exists) {
                if (error) {
                    *error = g_dbus_error_new_for_dbus_error(
                        "org.bluez.Error.AlreadyExists", "Profile already exists");
                }
                return nullptr;
            }
            return g_variant_new("()");
        }
        if (std::string_view{interface_name} == "org.bluez.ProfileManager1" &&
            std::string_view{method_name} == "UnregisterProfile") {
            ++unregister_calls;
            consume();
            if (fail_unregister_timeout) {
                g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT, "Timeout was reached");
                return nullptr;
            }
            return g_variant_new("()");
        }
    }
    return real_call_sync(connection, bus_name, object_path, interface_name, method_name,
                          parameters, reply_type, flags, timeout_msec, cancellable, error);
}
}
namespace {
class BluezStartup : public ::testing::Test {
protected:
    GMainContext* context{};
    std::string address;
    void SetUp() override {
        overdue = Overdue::none;
        owner_mode = OwnerMode::passthrough;
        fake_owner_name.clear();
        intercept_bluez = false;
        fail_register_timeout = false;
        register_already_exists = false;
        fail_unregister_timeout = false;
        register_calls = unregister_calls = 0;
        clock_offset = 0;
        initialized = closed = sockets_created = sockets_destroyed = 0;
        const auto* value = std::getenv("DBUS_SESSION_BUS_ADDRESS");
        ASSERT_NE(value, nullptr);
        address = value;
        context = g_main_context_new();
        g_main_context_push_thread_default(context);
    }
    void TearDown() override {
        if (!context) return;
        while (g_main_context_pending(context)) g_main_context_iteration(context, FALSE);
        g_main_context_pop_thread_default(context);
        g_main_context_unref(context);
    }
};
TEST_F(BluezStartup, BusRemainsUsableWhenIndependentDuplicateIsReleased) {
    // Given a real private message bus, not a peer-to-peer Hello substitute.
    // When startup returns a timely connection and releases its abort wrapper.
    auto* bus = aa::helper::bluez_adapter::connect_bus(address, context);
    ASSERT_NE(bus, nullptr);
    // Then the duplicate is destroyed while the assigned unique name still works.
    EXPECT_EQ(sockets_created, 1U);
    EXPECT_EQ(sockets_destroyed, 1U);
    const auto* name = g_dbus_connection_get_unique_name(bus);
    EXPECT_NE(name, nullptr);
    auto* reply = g_dbus_connection_call_sync(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
        "org.freedesktop.DBus", "ListNames", nullptr, G_VARIANT_TYPE("(as)"),
        G_DBUS_CALL_FLAGS_NO_AUTO_START, 1000, nullptr, nullptr);
    EXPECT_NE(reply, nullptr);
    bool found = false;
    if (reply) {
        auto* names = g_variant_get_child_value(reply, 0);
        GVariantIter iter;
        g_variant_iter_init(&iter, names);
        const char* current{};
        while (g_variant_iter_next(&iter, "&s", &current)) {
            if (name && std::string_view{current} == name) found = true;
        }
        g_variant_unref(names);
        g_variant_unref(reply);
    }
    EXPECT_TRUE(found);
    g_dbus_connection_close_sync(bus, nullptr, nullptr);
    g_object_unref(bus);
}
TEST_F(BluezStartup, LateInitializationDrainsCloseBeforeReturningUnavailable) {
    // Given actual Hello completion dispatched before an overdue timeout source.
    overdue = Overdue::initialization;
    // When the absolute deadline is checked in the initialization callback.
    auto* bus = aa::helper::bluez_adapter::connect_bus(address, context);
    // Then no bus escapes, and its explicit close callback has already drained.
    EXPECT_EQ(bus, nullptr);
    EXPECT_EQ(initialized, 1U);
    EXPECT_EQ(closed, 1U);
    EXPECT_EQ(sockets_created, 1U);
    EXPECT_EQ(sockets_destroyed, 1U);
    if (bus) { g_dbus_connection_close_sync(bus, nullptr, nullptr); g_object_unref(bus); }
}
TEST_F(BluezStartup, LateAcquisitionNeverStartsAuthentication) {
    // Given a real acquired socket whose completion beats an overdue timer.
    overdue = Overdue::acquisition;
    // When startup checks the original deadline before stream handoff.
    auto* bus = aa::helper::bluez_adapter::connect_bus(address, context);
    // Then the stream is rejected without starting another stage or deadline.
    EXPECT_EQ(bus, nullptr);
    EXPECT_EQ(initialized, 0U);
    EXPECT_EQ(sockets_created, 0U);
    if (bus) { g_dbus_connection_close_sync(bus, nullptr, nullptr); g_object_unref(bus); }
}
TEST_F(BluezStartup, GetNameOwnerTimeoutPreservesRegisteredAndAmbiguousProfileHold) {
    std::string tmpl = "/tmp/aa-bluez-owner-XXXXXX";
    ASSERT_NE(::mkdtemp(tmpl.data()), nullptr);
    ASSERT_EQ(::chmod(tmpl.c_str(), 0700), 0);
    struct DirCleanup {
        std::filesystem::path path;
        ~DirCleanup() { std::error_code ec; std::filesystem::remove_all(path, ec); }
    } cleanup{tmpl};

    owner_mode = OwnerMode::fake_owner;
    fake_owner_name = ":1.100";
    intercept_bluez = true;

    aa::helper::BluezBackend backend(address, std::chrono::steady_clock::now, tmpl, ::geteuid(), true);
    ASSERT_TRUE(backend.available()) << backend.state_error();

    // 1. Registered profile hold survives a GetNameOwner timeout (not treated as NameHasNoOwner).
    auto reg = backend.apply(aa::helper::Action::register_profile, 0);
    ASSERT_TRUE(reg.has_value());
    EXPECT_EQ(reg.value(), aa::helper::State::active);
    EXPECT_EQ(register_calls, 1U);

    owner_mode = OwnerMode::timeout;
    auto status_during_timeout = backend.apply(aa::helper::Action::profile_status, 0);
    ASSERT_TRUE(status_during_timeout.has_value());
    EXPECT_EQ(status_during_timeout.value(), aa::helper::State::unavailable);

    // When GetNameOwner recovers with the same owner, the profile hold is still active.
    // Managed mode rejects unregister_profile and retires via retire_bluetooth without calling
    // UnregisterProfile (#535).
    owner_mode = OwnerMode::fake_owner;
    auto status_after_timeout = backend.apply(aa::helper::Action::profile_status, 0);
    ASSERT_TRUE(status_after_timeout.has_value());
    EXPECT_EQ(status_after_timeout.value(), aa::helper::State::active);

    auto unreg = backend.apply(aa::helper::Action::unregister_profile, 0);
    EXPECT_FALSE(unreg.has_value());
    EXPECT_EQ(unregister_calls, 0U);

    auto retired = backend.apply(aa::helper::Action::retire_bluetooth, 0);
    ASSERT_TRUE(retired.has_value());
    EXPECT_EQ(retired.value(), aa::helper::State::inactive);
    EXPECT_EQ(unregister_calls, 0U);
    EXPECT_EQ(backend.bluetooth_baseline(), aa::helper::BluetoothBaseline::refusing);

    // 2. Ambiguous RegisterProfile timeout on a fresh BlueZ owner leaves profile_unknown set
    //    without calling UnregisterProfile in managed mode, and survives a GetNameOwner timeout.
    owner_mode = OwnerMode::absent;
    (void)backend.apply(aa::helper::Action::profile_status, 0);
    owner_mode = OwnerMode::fake_owner;
    fake_owner_name = ":1.102";
    fail_register_timeout = true;
    auto ambig = backend.apply(aa::helper::Action::register_profile, 0);
    EXPECT_FALSE(ambig.has_value());
    EXPECT_EQ(register_calls, 2U);
    EXPECT_EQ(unregister_calls, 0U);
    EXPECT_EQ(backend.bluetooth_baseline(), aa::helper::BluetoothBaseline::unavailable);

    owner_mode = OwnerMode::timeout;
    auto ambig_timeout = backend.apply(aa::helper::Action::profile_status, 0);
    ASSERT_TRUE(ambig_timeout.has_value());
    EXPECT_EQ(ambig_timeout.value(), aa::helper::State::unavailable);

    owner_mode = OwnerMode::fake_owner;
    auto ambig_recovered = backend.apply(aa::helper::Action::profile_status, 0);
    ASSERT_TRUE(ambig_recovered.has_value());
    EXPECT_EQ(ambig_recovered.value(), aa::helper::State::unavailable);

    // 2b. Retrying RegisterProfile on the same BlueZ owner receives AlreadyExists (late first
    //     registration applied by BlueZ 5.72) -> resolves profile_unknown to refusing with zero
    //     UnregisterProfile calls, and a subsequent grant succeeds on the same owner.
    fail_register_timeout = false;
    register_already_exists = true;
    auto retry_retire = backend.apply(aa::helper::Action::retire_bluetooth, 0);
    ASSERT_TRUE(retry_retire.has_value());
    EXPECT_EQ(retry_retire.value(), aa::helper::State::inactive);
    EXPECT_EQ(register_calls, 3U);
    EXPECT_EQ(unregister_calls, 0U);
    EXPECT_EQ(backend.bluetooth_baseline(), aa::helper::BluetoothBaseline::refusing);
    auto regrant = backend.apply(aa::helper::Action::register_profile, 0);
    ASSERT_TRUE(regrant.has_value());
    EXPECT_EQ(regrant.value(), aa::helper::State::active);
    EXPECT_EQ(register_calls, 3U);
    EXPECT_EQ(unregister_calls, 0U);
    register_already_exists = false;

    // 3. Only an explicit NameHasNoOwner proves org.bluez is absent and clears the hold.
    owner_mode = OwnerMode::absent;
    auto absent_status = backend.apply(aa::helper::Action::profile_status, 0);
    ASSERT_TRUE(absent_status.has_value());
    EXPECT_EQ(absent_status.value(), aa::helper::State::unavailable);

    owner_mode = OwnerMode::fake_owner;
    fake_owner_name = ":1.101";
    auto clean_status = backend.apply(aa::helper::Action::profile_status, 0);
    ASSERT_TRUE(clean_status.has_value());
    EXPECT_EQ(clean_status.value(), aa::helper::State::inactive);
    EXPECT_EQ(backend.bluetooth_baseline(), aa::helper::BluetoothBaseline::refusing);
    EXPECT_EQ(unregister_calls, 0U);
}
}
