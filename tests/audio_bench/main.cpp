// SPDX-License-Identifier: GPL-3.0-or-later
#include "Bench.hpp"

#include <spa/param/buffers.h>
#include <spa/param/param.h>
#include <unistd.h>

#include <cstdlib>

namespace bench {
void Loop::commands(std::function<void(const std::string&)> call) {
    readable(STDIN_FILENO, [call = std::move(call), text = std::string{}]() mutable {
        char buffer[512];
        const auto n = read(STDIN_FILENO, buffer, sizeof buffer);
        if (n <= 0) return call("quit");
        text.append(buffer, static_cast<std::size_t>(n));
        for (auto end = text.find('\n'); end != std::string::npos; end = text.find('\n')) {
            const auto line = text.substr(0, end);
            text.erase(0, end + 1);
            call(line);
        }
    });
}

void open_stream(pw_stream*& slot, pw_loop* loop, const StreamSpec& spec, const pw_stream_events* events, void* data) {
    // No session manager runs, so each node sets up its own ports and bench.py
    // links them. An ordinary audio stream becomes 32-bit float at the graph
    // rate and drops metadata; passthrough keeps the PCM and the metadata.
    auto* properties = pw_properties_new(PW_KEY_NODE_NAME, spec.name.c_str(),
        PW_KEY_MEDIA_CLASS, spec.carrier ? "AndroidAuto/Role" : spec.output ? "Stream/Output/Audio" : "Stream/Input/Audio",
        PW_KEY_NODE_AUTOCONNECT, "false",
        "adapter.auto-port-config", spec.carrier ? "{ mode = passthrough }" : "{ mode = dsp }", nullptr);
    // One connection per process, with a real-time data thread where allowed.
    static auto* core = pw_context_connect(pw_context_new(loop,
        pw_properties_new(PW_KEY_CONFIG_NAME, "client-rt.conf", nullptr), 0), nullptr, 0);
    static spa_hook hooks[8];
    static unsigned streams = 0;
    auto* stream = slot = core && streams < 8 ? pw_stream_new(core, spec.name.c_str(), properties) : nullptr;
    if (stream) pw_stream_add_listener(stream, &hooks[streams++], events, data);
    std::uint8_t buffer[1024];
    spa_pod_builder builder{};
    spa_pod_builder_init(&builder, buffer, sizeof buffer);
    spa_audio_info_raw info{};
    info.format = spec.carrier ? SPA_AUDIO_FORMAT_S16_LE : SPA_AUDIO_FORMAT_F32_LE;
    info.rate = spec.rate;
    info.channels = spec.channels;
    info.position[0] = spec.channels == 2 ? SPA_AUDIO_CHANNEL_FL : SPA_AUDIO_CHANNEL_MONO;
    info.position[1] = SPA_AUDIO_CHANNEL_FR;
    const spa_pod* params[] = {spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat, &info)};
    unsigned flags = PW_STREAM_FLAG_MAP_BUFFERS;
    // The producer drives its own stream, one record per graph cycle. Everyone
    // else copies in the data thread: a consumer that took buffers in its main
    // thread lost records when that thread stalled.
    flags |= spec.carrier && spec.output ? PW_STREAM_FLAG_DRIVER : PW_STREAM_FLAG_RT_PROCESS;
    if (!stream || pw_stream_connect(stream, spec.output ? PW_DIRECTION_OUTPUT : PW_DIRECTION_INPUT, PW_ID_ANY,
                                     static_cast<pw_stream_flags>(flags), params, 1) < 0) {
        std::fprintf(stderr, "cannot open stream %s\n", spec.name.c_str());
        std::exit(1);
    }
}

void carrier_params(pw_stream* stream, const spa_pod* format) {
    spa_audio_info_raw info{};
    spa_format_audio_raw_parse(format, &info);
    std::uint8_t buffer[1024];
    spa_pod_builder builder{};
    spa_pod_builder_init(&builder, buffer, sizeof buffer);
    const spa_pod* params[] = {
        static_cast<const spa_pod*>(spa_pod_builder_add_object(&builder, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers, SPA_PARAM_BUFFERS_buffers, SPA_POD_Int(4),
            SPA_PARAM_BUFFERS_blocks, SPA_POD_Int(1), SPA_PARAM_BUFFERS_size, SPA_POD_Int(block_size),
            SPA_PARAM_BUFFERS_stride, SPA_POD_Int(2 * static_cast<int>(info.channels)))),
        static_cast<const spa_pod*>(spa_pod_builder_add_object(&builder, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Header),
            SPA_PARAM_META_size, SPA_POD_Int(sizeof(spa_meta_header)))),
        static_cast<const spa_pod*>(spa_pod_builder_add_object(&builder, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type, SPA_POD_Id(record_meta),
            SPA_PARAM_META_size, SPA_POD_Int(header_size)))};
    pw_stream_update_params(stream, params, 3);
}
} // namespace bench

int main(int argc, char** argv) {
    const std::vector<std::string> args(argv + 1, argv + argc);
    if (args.size() < 2) return 2;
    pw_init(nullptr, nullptr);
    const auto number = [&](std::size_t i) { return static_cast<unsigned>(std::stoul(args.at(i))); };
    if (args[0] == "source" && args.size() == 7)
        return bench::source(args[1], args[2] == "pipewire", args[3], number(4), number(5), args[6] == "usb");
    if (args[0] == "consumer" && args.size() == 5)
        return bench::consumer(args[1], args[2] == "pipewire", number(3), args[4]);
    if (args[0] == "capture") return bench::capture(args[1]);
    if (args[0] == "locate") return bench::locate(args[1]);
    if (args[0] == "render") return bench::render(args[1], args.size() == 3 && args[2] == "mute");
    return 2;
}
