// SPDX-License-Identifier: GPL-3.0-or-later
#include "Framing.hpp"

#include <aa/protocol/AvSink.hpp>

#include <aap_protobuf/service/control/message/UpdateUiConfigReply.pb.h>
#include <aap_protobuf/service/control/message/UpdateUiConfigRequest.pb.h>
#include <aap_protobuf/service/media/sink/MediaMessageId.pb.h>

namespace aa::protocol {
namespace {
namespace wire = aap_protobuf::service::control::message;
namespace shared = aap_protobuf::service::media::shared::message;
namespace ids = aap_protobuf::service::media::sink;

static_assert(ids::MEDIA_MESSAGE_UPDATE_UI_CONFIG_REQUEST == kVideoUiConfigRequest);
static_assert(ids::MEDIA_MESSAGE_UPDATE_UI_CONFIG_REPLY == kVideoUiConfigPeerUpdate);

void write_insets(shared::Insets& wire_insets, const config::ScreenInsets& insets) {
    wire_insets.set_top(insets.top);
    wire_insets.set_bottom(insets.bottom);
    wire_insets.set_left(insets.left);
    wire_insets.set_right(insets.right);
}

config::ScreenInsets read_insets(const shared::Insets& insets) {
    return {insets.top(), insets.bottom(), insets.left(), insets.right()};
}
} // namespace

core::Result<std::vector<std::byte>> encode(const VideoUiConfig& config) {
    if (config.theme && *config.theme > 2) { return aasdk_adapter::malformed(); }
    wire::UpdateUiConfigRequest request;
    auto& ui = *request.mutable_ui_config();
    if (config.margins) { write_insets(*ui.mutable_margins(), *config.margins); }
    if (config.content_insets) { write_insets(*ui.mutable_content_insets(), *config.content_insets); }
    if (config.stable_content_insets) {
        write_insets(*ui.mutable_stable_content_insets(), *config.stable_content_insets);
    }
    if (config.theme) { ui.set_ui_theme(static_cast<shared::UiTheme>(*config.theme)); }
    return aasdk_adapter::framed_id(kVideoUiConfigRequest, request);
}

core::Result<VideoUiConfig> decode_video_ui_config_peer_update(std::span<const std::byte> payload) {
    using namespace aasdk_adapter;
    const auto body = control_body(payload, static_cast<ControlMessageId>(kVideoUiConfigPeerUpdate));
    if (!body) { return body.error(); }
    wire::UpdateUiConfigReply reply;
    constexpr int envelope_tags[]{1};
    if (!parse_body_with_extension_policy(reply, body.value(), envelope_tags, kStrictExtensionPolicy)
        || !reply.has_ui_config()) {
        return malformed();
    }

    const auto& ui = reply.ui_config();
    constexpr int config_tags[]{1, 2, 3, 4};
    // Log the understood fields even if a newer phone includes extensions.
    if (classify_unknown_fields(ui, config_tags).malformed()) { return malformed(); }
    constexpr int inset_tags[]{1, 2, 3, 4};
    for (const auto* insets : {&ui.margins(), &ui.content_insets(), &ui.stable_content_insets()}) {
        if (classify_unknown_fields(*insets, inset_tags).malformed()) { return malformed(); }
    }

    VideoUiConfig config{};
    if (ui.has_margins()) { config.margins = read_insets(ui.margins()); }
    if (ui.has_content_insets()) { config.content_insets = read_insets(ui.content_insets()); }
    if (ui.has_stable_content_insets()) {
        config.stable_content_insets = read_insets(ui.stable_content_insets());
    }
    if (ui.has_ui_theme()) { config.theme = static_cast<std::uint32_t>(ui.ui_theme()); }
    return config;
}
} // namespace aa::protocol
