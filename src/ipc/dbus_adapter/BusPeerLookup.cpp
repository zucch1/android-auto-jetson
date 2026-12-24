// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/ipc/BusPeerLookup.hpp>

#include "BusConnection.hpp"

namespace aa::ipc {

namespace {

[[nodiscard]] Error normalize_lookup_error(Error error) noexcept {
    if (error.code() == ErrorCode::transport_unauthorized_peer) {
        return Error{ErrorCode::ipc_peer_unauthorized};
    }
    return error;
}

} // namespace

struct BusPeerLookup::Impl final {
    explicit Impl(core::Result<dbus_adapter::BusConnection> result) : connection(std::move(result)) {}
    core::Result<dbus_adapter::BusConnection> connection;

    [[nodiscard]] bool is_open() const noexcept {
        return connection.has_value() && connection.value().native_handle() >= 0;
    }

    [[nodiscard]] core::Result<dbus_adapter::BusConnection*> ensure_connected() {
        if (!is_open()) {
            connection = dbus_adapter::BusConnection::connect_session();
        }
        if (!connection.has_value()) {
            return connection.error();
        }
        if (connection.value().native_handle() < 0) {
            return Error{ErrorCode::transport_closed};
        }
        return &connection.value();
    }

    template <typename Fn>
    auto call_with_reconnect(Fn&& fn) -> decltype(fn(std::declval<dbus_adapter::BusConnection&>())) {
        using Result = decltype(fn(std::declval<dbus_adapter::BusConnection&>()));
        auto conn = ensure_connected();
        if (!conn.has_value()) {
            return Result{normalize_lookup_error(conn.error())};
        }
        auto result = fn(*conn.value());
        if (result.has_value()) {
            return result;
        }
        if (!is_open() || result.error().code() == ErrorCode::transport_closed) {
            connection = dbus_adapter::BusConnection::connect_session();
            if (is_open()) {
                result = fn(connection.value());
                if (result.has_value()) {
                    return result;
                }
            }
        }
        return Result{normalize_lookup_error(result.error())};
    }
};

BusPeerLookup::BusPeerLookup()
    : impl_(std::make_unique<Impl>(dbus_adapter::BusConnection::connect_session())) {}

BusPeerLookup::~BusPeerLookup() = default;

bool BusPeerLookup::connected() const noexcept {
    return impl_ && impl_->is_open();
}

const BusName& BusPeerLookup::unique_name() const {
    static const BusName kDisconnected{};
    if (!connected()) {
        return kDisconnected;
    }
    return impl_->connection.value().unique_name();
}

core::Result<std::uint32_t> BusPeerLookup::unix_uid(const BusName& name) const {
    if (!impl_) {
        return Error{ErrorCode::transport_unavailable};
    }
    return impl_->call_with_reconnect(
        [&](dbus_adapter::BusConnection& conn) { return conn.get_connection_unix_uid(name); });
}

core::Result<BusName> BusPeerLookup::name_owner(const BusName& name) const {
    if (!impl_) {
        return Error{ErrorCode::transport_unavailable};
    }
    return impl_->call_with_reconnect(
        [&](dbus_adapter::BusConnection& conn) { return conn.get_name_owner(name); });
}

} // namespace aa::ipc
