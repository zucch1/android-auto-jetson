// SPDX-License-Identifier: GPL-3.0-or-later
#include "MediaConfiguration.hpp"
#include "Framing.hpp"
#include "UnknownFields.hpp"

#include <aap_protobuf/service/media/shared/message/MediaCodecType.pb.h>
#include <aap_protobuf/service/media/sink/message/AudioStreamType.pb.h>
#include <aap_protobuf/service/sensorsource/message/SensorType.pb.h>

namespace aa::protocol::aasdk_adapter {
namespace media = aap_protobuf::service::media;
namespace sink = media::sink::message;
namespace shared = media::shared::message;
namespace sensor = aap_protobuf::service::sensorsource::message;
static_assert(sensor::SENSOR_NIGHT_MODE == 10);

namespace {

// Pinned-schema tag sets for the unknown-field separation (pre-28 conformance):
// entries carrying a tag from these sets could not be interpreted (unknown
// enum value or wire-type mismatch) and are malformed; entries with any other
// tag are extension fields (see UnknownFields.hpp). The strict profile rejects
// both classes - today's behavior - so this split is behavior-preserving until
// the extension policy is explicitly flipped on phone evidence.
constexpr int kServiceTags[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14};
constexpr int kMediaSinkServiceTags[] = {1, 2, 3, 4, 5, 6, 7, 8};
constexpr int kInputSourceServiceTags[] = {1, 2, 3, 4, 5};
constexpr int kVideoConfigurationTags[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
constexpr int kAudioConfigurationTags[] = {1, 2, 3};

[[nodiscard]] bool rejects_unknown(const google::protobuf::Message& message,
                                  std::span<const int> known_tags) {
    return classify_unknown_fields(message, known_tags)
        .rejected_under(kStrictExtensionPolicy);
}

void put_insets(shared::Insets& wire, const config::ScreenInsets& i) {
    wire.set_top(i.top); wire.set_bottom(i.bottom); wire.set_left(i.left); wire.set_right(i.right);
}
config::ScreenInsets read_insets(const shared::Insets& i) {
    return {i.top(), i.bottom(), i.left(), i.right()};
}

} // namespace

core::Result<ServiceConfiguration>
read_configuration(const aap_protobuf::service::Service& entry, ChannelRole role) {
    // Proto2 stores unknown optional enums as unknown fields and returns the
    // default enum value. That silent-default fallback is the malformed class
    // and is rejected here; unseen tags are the extension class and follow the
    // explicit strict policy (UnknownFields.hpp). Both rejections are the
    // pre-28 behavior, now typed instead of conflated.
    if (rejects_unknown(entry, kServiceTags)
        || (entry.has_media_sink_service()
            && rejects_unknown(entry.media_sink_service(), kMediaSinkServiceTags))) {
        return malformed();
    }
    switch (role) {
    case ChannelRole::sensors: {
        const auto& wire = entry.sensor_source_service();
        constexpr int service_tags[] = {1, 2, 3, 4};
        constexpr int sensor_tags[] = {1};
        if (rejects_unknown(wire, service_tags) || wire.sensors_size() < 1 || wire.sensors_size() > 3
            || wire.has_location_characterization() || wire.supported_fuel_types_size() != 0
            || wire.supported_ev_connector_types_size() != 0) {
            return malformed();
        }
        SensorConfiguration config;
        for (const auto& item : wire.sensors()) {
            if (rejects_unknown(item, sensor_tags) || !item.has_sensor_type()
                || (item.sensor_type() != sensor::SENSOR_NIGHT_MODE && item.sensor_type() != sensor::SENSOR_LOCATION
                    && item.sensor_type() != sensor::SENSOR_DRIVING_STATUS_DATA)) { return malformed(); }
            config.kinds.push_back(static_cast<SensorKind>(item.sensor_type()));
        }
        // The allowed order and combinations have one authority.
        if (const auto valid = validate_service({ServiceKey{1}, role, config}); !valid) { return valid.error(); }
        return ServiceConfiguration{std::move(config)};
    }
    case ChannelRole::input: {
        const auto& input = entry.input_source_service();
        if (rejects_unknown(input, kInputSourceServiceTags)
            || input.touchscreen_size() != 0 || input.touchpad_size() != 0
            || input.keycodes_supported_size() > static_cast<int>(kMaxButtonKeycodes)) {
            return malformed();
        }
        ButtonConfiguration config;
        for (const auto keycode : input.keycodes_supported()) { config.keycodes.push_back(keycode); }
        return ServiceConfiguration{std::move(config)};
    }
    case ChannelRole::video: {
        const auto& wire = entry.media_sink_service();
        if (wire.audio_configs_size() != 0 || wire.has_audio_type()
            || (wire.available_type() != shared::MEDIA_CODEC_VIDEO_H264_BP
                && wire.available_type() != shared::MEDIA_CODEC_VIDEO_H265
                && wire.available_type() != shared::MEDIA_CODEC_VIDEO_VP9 && wire.available_type() != shared::MEDIA_CODEC_VIDEO_AV1)
            || wire.video_configs_size() > static_cast<int>(kMaxVideoProfiles)) {
            return malformed();
        }
        VideoConfiguration config;
        for (const auto& video : wire.video_configs()) {
            if (rejects_unknown(video, kVideoConfigurationTags)
                || !video.has_codec_resolution() || !video.has_frame_rate()
                || !video.has_video_codec_type()
                || (video.video_codec_type() != shared::MEDIA_CODEC_VIDEO_H264_BP
                    && video.video_codec_type() != shared::MEDIA_CODEC_VIDEO_H265
                    && video.video_codec_type() != shared::MEDIA_CODEC_VIDEO_VP9 && video.video_codec_type() != shared::MEDIA_CODEC_VIDEO_AV1)
                || (video.frame_rate() != sink::VIDEO_FPS_30 && video.frame_rate() != sink::VIDEO_FPS_60)) {
                return malformed();
            }
            config::Screen screen;
            screen.density = video.has_density() ? video.density() : 160;
            if (video.has_width_margin()) { screen.width_margin = video.width_margin(); }
            if (video.has_height_margin()) { screen.height_margin = video.height_margin(); }
            if (video.has_real_density()) { screen.real_density = video.real_density(); }
            if (video.has_pixel_aspect_ratio_e4()) { screen.pixel_aspect_ratio_e4 = video.pixel_aspect_ratio_e4(); }
            if (video.has_decoder_additional_depth()) { screen.decoder_additional_depth = video.decoder_additional_depth(); }

            if (video.has_ui_config()) {
                const auto& ui = video.ui_config();
                constexpr int ui_tags[] = {1, 2, 3, 4};
                constexpr int inset_tags[] = {1, 2, 3, 4};
                if (rejects_unknown(ui, ui_tags)
                    || rejects_unknown(ui.margins(), inset_tags)
                    || rejects_unknown(ui.content_insets(), inset_tags)
                    || rejects_unknown(ui.stable_content_insets(), inset_tags)) { return malformed(); }
                if (ui.has_margins()) { screen.margins = read_insets(ui.margins()); }
                if (ui.has_content_insets()) { screen.content_insets = read_insets(ui.content_insets()); }
                if (ui.has_stable_content_insets()) { screen.stable_content_insets = read_insets(ui.stable_content_insets()); }
                if (ui.has_ui_theme()) { screen.theme = static_cast<std::uint32_t>(ui.ui_theme()); }
            }
            VideoProfile profile{};
            const auto resolution = static_cast<unsigned>(video.codec_resolution());
            if (resolution < 1 || resolution > 9) { return malformed(); }
            profile.width = kVideoResolutions[resolution-1].width;
            profile.height = kVideoResolutions[resolution-1].height;
            profile.fps = video.frame_rate() == sink::VIDEO_FPS_60 ? 60 : 30;
            profile.codec = static_cast<VideoCodec>(video.video_codec_type());
            // The first entry defines the screen in its own pixels; every later
            // entry must carry exactly that screen scaled into its pixels.
            // Obsolete viewing_distance (field 7) is deliberately ignored.
            if (config.profiles.empty()) {
                config.screen = screen;
            } else if (screen != config::scale_screen(config.screen,
                           {config.profiles.front().width, config.profiles.front().height},
                           {profile.width, profile.height})) {
                return malformed();
            }
            config.profiles.push_back(profile);
        }
        return ServiceConfiguration{std::move(config)};
    }
    case ChannelRole::media_audio:
    case ChannelRole::guidance_audio:
    case ChannelRole::system_audio:
    case ChannelRole::speech_audio: {
        const auto& wire = entry.media_sink_service();
        if (wire.video_configs_size() != 0
            || wire.available_type() != shared::MEDIA_CODEC_AUDIO_PCM
            || wire.audio_configs_size() > static_cast<int>(kMaxMediaProfiles)) {
            return malformed();
        }
        AudioConfiguration config;
        for (const auto& audio : wire.audio_configs()) {
            if (rejects_unknown(audio, kAudioConfigurationTags)
                || audio.number_of_bits() > 255 || audio.number_of_channels() > 255) {
                return malformed();
            }
            config.profiles.push_back({audio.sampling_rate(),
                                      static_cast<std::uint8_t>(audio.number_of_bits()),
                                      static_cast<std::uint8_t>(audio.number_of_channels())});
        }
        return ServiceConfiguration{std::move(config)};
    }
    case ChannelRole::microphone: {
        const auto& source = entry.media_source_service();
        constexpr int source_tags[] = {1, 2, 3};
        if (rejects_unknown(source, source_tags) || !source.has_audio_config()
            || source.available_type() != shared::MEDIA_CODEC_AUDIO_PCM
            || source.available_while_in_call()) { return malformed(); }
        const auto& audio = source.audio_config();
        if (rejects_unknown(audio, kAudioConfigurationTags)
            || !audio.IsInitialized() || audio.sampling_rate() != 16000
            || audio.number_of_bits() != 16 || audio.number_of_channels() != 1) {
            return malformed();
        }
        return ServiceConfiguration{MicrophoneConfiguration{{16000, 16, 1}}};
    }
    case ChannelRole::wifi_projection: {
        const auto& wire = entry.wifi_projection_service();
        constexpr int wifi_tags[] = {1};
        if (rejects_unknown(wire, wifi_tags)) { return malformed(); }
        WifiProjectionConfiguration config;
        if (wire.has_car_wifi_bssid()) { config.car_wifi_bssid = wire.car_wifi_bssid(); }
        return ServiceConfiguration{std::move(config)};
    }
    case ChannelRole::bluetooth_projection:
    case ChannelRole::diagnostics:
        return Error{ErrorCode::protocol_unsupported_channel};
    }
    return malformed();
}

core::Result<void> put_configuration(aap_protobuf::service::Service& entry,
                                    const ServiceDescriptor& descriptor) {
    if (const auto valid = validate_service(descriptor); !valid) { return valid.error(); }
    switch (descriptor.role) {
    case ChannelRole::sensors:
        for (const auto kind : std::get<SensorConfiguration>(descriptor.configuration).kinds) {
            if (kind != SensorKind::night_mode && kind != SensorKind::location
                && kind != SensorKind::driving_status) { return malformed(); }
            entry.mutable_sensor_source_service()->add_sensors()->set_sensor_type(
                static_cast<sensor::SensorType>(kind));
        }
        return {};
    case ChannelRole::video: {
        auto* wire = entry.mutable_media_sink_service();
        const auto& configuration = std::get<VideoConfiguration>(descriptor.configuration);
        if (configuration.profiles.front().codec == VideoCodec::h264) {
            wire->set_available_type(shared::MEDIA_CODEC_VIDEO_H264_BP);
        } else { wire->set_available_type(static_cast<shared::MediaCodecType>(configuration.profiles.front().codec)); }
        for (const auto profile : configuration.profiles) {
            auto* video = wire->add_video_configs();
            video->set_codec_resolution(static_cast<sink::VideoCodecResolutionType>(video_resolution_index(profile.width, profile.height)));
            video->set_frame_rate(profile.fps == 60 ? sink::VIDEO_FPS_60 : sink::VIDEO_FPS_30);
            video->set_video_codec_type(static_cast<shared::MediaCodecType>(profile.codec));
            const auto screen = config::scale_screen(
                configuration.screen,
                {configuration.profiles.front().width, configuration.profiles.front().height},
                {profile.width, profile.height});
            video->set_density(screen.density);
            if (screen.width_margin) { video->set_width_margin(*screen.width_margin); }
            if (screen.height_margin) { video->set_height_margin(*screen.height_margin); }
            if (screen.real_density) { video->set_real_density(*screen.real_density); }
            if (screen.pixel_aspect_ratio_e4) { video->set_pixel_aspect_ratio_e4(*screen.pixel_aspect_ratio_e4); }
            if (screen.decoder_additional_depth) { video->set_decoder_additional_depth(*screen.decoder_additional_depth); }

            if (screen.margins) { put_insets(*video->mutable_ui_config()->mutable_margins(), *screen.margins); }
            if (screen.content_insets) { put_insets(*video->mutable_ui_config()->mutable_content_insets(), *screen.content_insets); }
            if (screen.stable_content_insets) { put_insets(*video->mutable_ui_config()->mutable_stable_content_insets(), *screen.stable_content_insets); }
            if (screen.theme) { video->mutable_ui_config()->set_ui_theme(static_cast<shared::UiTheme>(*screen.theme)); }
        }
        return {};
    }
    case ChannelRole::media_audio:
    case ChannelRole::guidance_audio:
    case ChannelRole::system_audio:
    case ChannelRole::speech_audio: {
        auto* wire = entry.mutable_media_sink_service();
        wire->set_available_type(shared::MEDIA_CODEC_AUDIO_PCM);
        switch (descriptor.role) {
        case ChannelRole::media_audio: wire->set_audio_type(sink::AUDIO_STREAM_MEDIA); break;
        case ChannelRole::guidance_audio: wire->set_audio_type(sink::AUDIO_STREAM_GUIDANCE); break;
        case ChannelRole::system_audio: wire->set_audio_type(sink::AUDIO_STREAM_SYSTEM_AUDIO); break;
        case ChannelRole::speech_audio: wire->set_audio_type(sink::AUDIO_STREAM_TELEPHONY); break;
        default: return malformed();
        }
        for (const auto profile : std::get<AudioConfiguration>(descriptor.configuration).profiles) {
            auto* audio = wire->add_audio_configs();
            audio->set_sampling_rate(profile.sampling_rate);
            audio->set_number_of_bits(profile.bits);
            audio->set_number_of_channels(profile.channels);
        }
        return {};
    }
    case ChannelRole::input:
        if (const auto& touch = std::get<ButtonConfiguration>(descriptor.configuration).test_touchscreen) {
            auto* wire = entry.mutable_input_source_service()->add_touchscreen();
            wire->set_width(touch->first);
            wire->set_height(touch->second);
        }
        for (const auto keycode : std::get<ButtonConfiguration>(descriptor.configuration).keycodes) {
            entry.mutable_input_source_service()->add_keycodes_supported(keycode);
        }
        return {};
    case ChannelRole::microphone: {
        auto* source = entry.mutable_media_source_service();
        source->set_available_type(shared::MEDIA_CODEC_AUDIO_PCM);
        source->set_available_while_in_call(false);
        const auto profile = std::get<MicrophoneConfiguration>(descriptor.configuration).profile;
        auto* audio = source->mutable_audio_config();
        audio->set_sampling_rate(profile.sampling_rate);
        audio->set_number_of_bits(profile.bits);
        audio->set_number_of_channels(profile.channels);
        return {};
    }
    case ChannelRole::wifi_projection: {
        auto* wire = entry.mutable_wifi_projection_service();
        const auto& config = std::get<WifiProjectionConfiguration>(descriptor.configuration);
        if (config.car_wifi_bssid) { wire->set_car_wifi_bssid(*config.car_wifi_bssid); }
        return {};
    }
    case ChannelRole::bluetooth_projection:
    case ChannelRole::diagnostics:
        return Error{ErrorCode::protocol_unsupported_channel};
    }
    return malformed();
}
} // namespace aa::protocol::aasdk_adapter
