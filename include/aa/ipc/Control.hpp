// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/core/Ids.hpp>
#include <aa/core/Result.hpp>

#include <cstdint>
#include <string_view>

namespace aa::ipc {

// Session D-Bus control surface (org.custom.AndroidAutoReceiver1, full XML in
// task 21). Low-rate control and status only: audio/video payloads never cross
// D-Bus and the surface grants no UI authority.
//
// Ownership/threading: the D-Bus adapter owns the bus connection on its own
// thread and parses wire arguments into these types at the boundary ("parse,
// don't validate"); every request is then posted to the session thread.
//
// Exactly one active session consumer may hold projection control. The adapter
// rejects callers whose Unix UID differs from the active session user, callers
// that do not own the registered consumer name, and anyone other than the
// active consumer for pairing requests. Unknown callers fail closed.
enum class ControlMethod {
    register_consumer,
    unregister_consumer,
    start_projection,
    stop_projection,
    request_add_phone,
    confirm_phone_pairing,
    cancel_phone_pairing,
    forget_phone,
    get_state,
    get_capabilities,
    set_display_viewport,
    ping,
    get_pairing_comparison,
    respond_pairing_comparison,
    get_pairing_candidate,
    request_idr_recovery,
    list_phones,
    get_pairing_outcome,
    set_projection_mode,
    set_transport_enabled,
    list_video_options,
    get_video_settings,
    set_video_path,
    set_video_profile,
    report_video_path,
    set_content_margins,
    get_content_margins_status,
    get_display_description,
    set_display_description,
    get_extended_capabilities,
    set_day_night,
    get_day_night,
    apply_settings_now,
    get_apply_status,
    get_runtime_settings,
    set_runtime_setting,
    reset_runtime_setting,
    set_screen_visible,
    set_location_provider,
    push_location,
    set_navigation_focus,
    get_navigation_focus,
    get_resources,
    grant_resource,
    refuse_resource,
    revoke_resource,
    get_grant,
    release_all,
    resume_grants,
    start_session,
    list_attached_phones,
    confirm_screen_retired,
    adopt_bonded_phone,
    lookup_phone,
    report_video_support,
    open_audio,
    confirm_audio_retired,
    reply_audio_focus,
    set_audio_focus,
};

// Stable wire names (the D-Bus introspection contract).
[[nodiscard]] constexpr std::string_view wire_name(ControlMethod method) noexcept {
    switch (method) {
    case ControlMethod::register_consumer: return "RegisterConsumer";
    case ControlMethod::unregister_consumer: return "UnregisterConsumer";
    case ControlMethod::start_projection: return "StartProjection";
    case ControlMethod::stop_projection: return "StopProjection";
    case ControlMethod::request_add_phone: return "RequestAddPhone";
    case ControlMethod::confirm_phone_pairing: return "ConfirmPhonePairing";
    case ControlMethod::cancel_phone_pairing: return "CancelPhonePairing";
    case ControlMethod::forget_phone: return "ForgetPhone";
    case ControlMethod::get_state: return "GetState";
    case ControlMethod::get_capabilities: return "GetCapabilities";
    case ControlMethod::set_display_viewport: return "SetDisplayViewport";
    case ControlMethod::ping: return "Ping";
    case ControlMethod::get_pairing_comparison: return "GetPairingComparison";
    case ControlMethod::respond_pairing_comparison: return "RespondPairingComparison";
    case ControlMethod::get_pairing_candidate: return "GetPairingCandidate";
    case ControlMethod::request_idr_recovery: return "RequestIdrRecovery";
    case ControlMethod::list_phones: return "ListPhones";
    case ControlMethod::get_pairing_outcome: return "GetPairingOutcome";
    case ControlMethod::set_projection_mode: return "SetProjectionMode";
    case ControlMethod::set_transport_enabled: return "SetTransportEnabled";
    case ControlMethod::list_video_options: return "ListVideoOptions";
    case ControlMethod::get_video_settings: return "GetVideoSettings";
    case ControlMethod::set_video_path: return "SetVideoPath";
    case ControlMethod::set_video_profile: return "SetVideoProfile";
    case ControlMethod::report_video_path: return "ReportVideoPath";
    case ControlMethod::set_content_margins: return "SetContentMargins";
    case ControlMethod::get_content_margins_status: return "GetContentMarginsStatus";
    case ControlMethod::get_display_description: return "GetDisplayDescription";
    case ControlMethod::set_display_description: return "SetDisplayDescription";
    case ControlMethod::get_extended_capabilities: return "GetExtendedCapabilities";
    case ControlMethod::set_day_night: return "SetDayNight";
    case ControlMethod::get_day_night: return "GetDayNight";
    case ControlMethod::apply_settings_now: return "ApplySettingsNow";
    case ControlMethod::get_apply_status: return "GetApplyStatus";
    case ControlMethod::get_runtime_settings: return "GetRuntimeSettings";
    case ControlMethod::set_runtime_setting: return "SetRuntimeSetting";
    case ControlMethod::set_screen_visible: return "SetScreenVisible";
    case ControlMethod::set_location_provider: return "SetLocationProvider";
    case ControlMethod::set_navigation_focus: return "SetNavigationFocus";
    case ControlMethod::get_navigation_focus: return "GetNavigationFocus";
    case ControlMethod::push_location: return "PushLocation";
    case ControlMethod::reset_runtime_setting: return "ResetRuntimeSetting";
    case ControlMethod::get_resources: return "GetResources";
    case ControlMethod::grant_resource: return "GrantResource";
    case ControlMethod::refuse_resource: return "RefuseResource";
    case ControlMethod::revoke_resource: return "RevokeResource";
    case ControlMethod::get_grant: return "GetGrant";
    case ControlMethod::release_all: return "ReleaseAll";
    case ControlMethod::resume_grants: return "ResumeGrants";
    case ControlMethod::start_session: return "StartSession";
    case ControlMethod::list_attached_phones: return "ListAttachedPhones";
    case ControlMethod::confirm_screen_retired: return "ConfirmScreenRetired";
    case ControlMethod::adopt_bonded_phone: return "AdoptBondedPhone";
    case ControlMethod::lookup_phone: return "LookupPhone";
    case ControlMethod::report_video_support: return "ReportVideoSupport";
    case ControlMethod::open_audio: return "OpenAudio";
    case ControlMethod::confirm_audio_retired: return "ConfirmAudioRetired";
    case ControlMethod::reply_audio_focus: return "ReplyAudioFocus";
    case ControlMethod::set_audio_focus: return "SetAudioFocus";
    }
    return {};
}

struct ConsumerIdentity final {
    core::ConsumerId consumer{};
    std::uint32_t unix_uid{};

    [[nodiscard]] friend constexpr bool operator==(const ConsumerIdentity&,
                                                   const ConsumerIdentity&) noexcept = default;
};

struct Viewport final {
    std::uint16_t width{};
    std::uint16_t height{};
    std::uint32_t dpi{};
};

struct AccessCheck final {
    ConsumerIdentity caller{};
    ConsumerIdentity active{};
    bool owns_registered_name{false};
};

enum class Authorization { allowed, wrong_uid, unowned_name, not_active_consumer };

// Single-consumer admission rule. Deny by default.
[[nodiscard]] constexpr Authorization authorize(const AccessCheck& check) noexcept {
    if (check.caller.unix_uid != check.active.unix_uid) {
        return Authorization::wrong_uid;
    }
    if (!check.owns_registered_name) {
        return Authorization::unowned_name;
    }
    if (!(check.caller.consumer == check.active.consumer)) {
        return Authorization::not_active_consumer;
    }
    return Authorization::allowed;
}

} // namespace aa::ipc
