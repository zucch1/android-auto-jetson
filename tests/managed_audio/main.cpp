// SPDX-License-Identifier: GPL-3.0-or-later
// Private-bus host fixture only. No production bus name, hardware or sink.
#include "Replay.hpp"
#include <gio/gio.h>
#include <sys/random.h>
#include <iostream>
#include <charconv>

namespace managed {
constexpr auto path = "/org/custom/AndroidAutoReceiver";
constexpr auto interface = "org.custom.AndroidAutoReceiver1";
constexpr auto xml = R"xml(
<node><interface name="org.custom.AndroidAutoReceiver1">
  <method name="GetExtendedCapabilities"><arg type="a{ss}" direction="out"/></method>
  <method name="RegisterConsumer"><arg type="s"/><arg type="t" direction="out"/></method>
  <method name="UnregisterConsumer"/>
  <method name="GetResources"><arg type="a{ss}" direction="out"/></method>
  <method name="ResumeGrants"><arg type="t"/><arg type="t"/></method>
  <method name="ReleaseAll"><arg type="t"/><arg type="t" direction="out"/></method>
  <method name="GrantResource">
    <arg type="t"/><arg type="s"/><arg type="t"/><arg type="t"/><arg type="a{ss}"/><arg type="t" direction="out"/>
  </method>
  <method name="RefuseResource"><arg type="t"/><arg type="s"/><arg type="t"/><arg type="s"/></method>
  <method name="RevokeResource"><arg type="t"/><arg type="s"/><arg type="t"/></method>
  <method name="GetGrant">
    <arg type="t"/><arg type="s"/><arg type="t"/><arg type="a{ss}" direction="out"/>
  </method>
  <method name="OpenAudio">
    <arg type="t"/><arg type="t"/><arg type="t"/><arg type="u"/><arg type="u"/>
    <arg type="h" direction="out"/><arg type="u" direction="out"/><arg type="u" direction="out"/>
  </method>
  <signal name="AudioFocusRequested">
    <arg type="t"/><arg type="t"/><arg type="t"/><arg type="t"/><arg type="t"/>
    <arg type="u"/><arg type="s"/>
  </signal>
  <method name="ReplyAudioFocus">
    <arg type="t"/><arg type="t"/><arg type="t"/><arg type="t"/><arg type="t"/><arg type="u"/>
  </method>
  <method name="TestFailNextSend"/>
  <method name="TestFocus"><arg type="u"/></method>
  <method name="ConfirmAudioRetired"><arg type="t"/><arg type="t"/><arg type="t"/><arg type="s"/></method>
  <method name="TestBeginDecode"><arg type="u"/><arg type="t"/><arg type="u"/><arg type="t"/></method>
  <method name="TestStep"><arg type="u"/><arg type="t"/><arg type="u"/><arg type="t"/></method>
  <method name="TestPump"><arg type="b" direction="out"/></method>
</interface></node>)xml";

bool parse_terms(GVariant* args, Terms& terms) {
    GVariantIter* it;
    g_variant_get_child(args, 4, "a{ss}", &it);
    const char *key, *value;
    std::map<std::string, unsigned*> remaining{
        {"max_frames", &terms.frames}, {"capacity_bytes", &terms.capacity},
        {"stall_ms", &terms.stall_ms}, {"retire_ms", &terms.retire_ms}};
    bool valid = true;
    while (g_variant_iter_next(it, "{&s&s}", &key, &value)) {
        auto field = remaining.find(key);
        if (field == remaining.end()) { valid = false; break; }
        const auto end = value + std::string_view(value).size();
        auto result = std::from_chars(value, end, *field->second);
        if (result.ec != std::errc{} || result.ptr != end) { valid = false; break; }
        remaining.erase(field);
    }
    g_variant_iter_free(it);
    return valid && remaining.empty();
}

GVariant* dictionary(const Fields& fields) {
    GVariantBuilder builder;
    g_variant_builder_init(&builder, G_VARIANT_TYPE("a{ss}"));
    for (const auto& [key, value] : fields)
        g_variant_builder_add(&builder, "{ss}", key.c_str(), value.c_str());
    return g_variant_new("(a{ss})", &builder);
}

class Service {
    GDBusConnection* bus_;
    const Id incarnation_;
    const aa::session::LinkKind link_;
    std::string owner_;
    guint watch_{};
    Id registration_{}, session_{}, grant_{}, want_{}, request_{}, pending_{};
    Id generation_{1}, barrier_{1}, next_want_{}, next_grant_{};
    std::string refusal_;
    Playback playback_;
    Terms terms_{};
    Id closing_{}, closing_session_{}, closing_registration_{};
    Clock::time_point deadline_;
    bool aa_clean_{}, output_clean_{};
    std::string reason_;
    std::unique_ptr<Replay> replay_;
    std::map<Id, Fields> history_;

    bool authorized(const char* sender) const {
        auto* result = g_dbus_connection_call_sync(bus_, "org.freedesktop.DBus",
            "/org/freedesktop/DBus", "org.freedesktop.DBus", "GetConnectionUnixUser",
            g_variant_new("(s)", sender), G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE,
            1000, nullptr, nullptr);
        if (!result) return false;
        guint uid;
        g_variant_get(result, "(u)", &uid);
        g_variant_unref(result);
        return uid == getuid();
    }

    aa::core::Result<void> focus(p::AudioFocusRequestType type) {
        if (!grant_ || barrier_) return aa::Error{aa::ErrorCode::transport_unauthorized_peer};
        pending_ = ++request_;
        if (!g_dbus_connection_emit_signal(bus_, owner_.c_str(), path, interface, "AudioFocusRequested",
            g_variant_new("(tttttus)", incarnation_, registration_, session_, grant_, pending_,
                          static_cast<unsigned>(type), "unknown"), nullptr)) {
            pending_ = 0;
            return aa::Error{aa::ErrorCode::transport_io};
        }
        return {};
    }

    Fields status() {
        playback_.reports();
        return snapshot();
    }

    Fields snapshot() {
        auto fields = playback_.status();
        if (closing_) {
            fields["reason"] = reason_;
            fields["aa_clean"] = aa_clean_ ? "true" : "false";
            fields["state"] = aa_clean_ && output_clean_ ? "released" :
                !aa_clean_ || Clock::now() >= deadline_ || closing_registration_ != registration_ ||
                fields.at("pressure") == "eof" ? "unproven" : "revoking";
        } else fields["state"] = playback_.active() ? "active" : "granted";
        return fields;
    }

    void finalize() {
        if (!aa_clean_ || !output_clean_) return;
        auto fields = snapshot();
        playback_.disconnect();
        history_[closing_] = std::move(fields);
        if (history_.size() > 64) history_.erase(history_.begin());
        closing_ = 0;
        if (!barrier_) want_ = ++next_want_;
    }

    void revoke(const char* reason) {
        pending_ = 0;
        if (!grant_) return;
        closing_ = std::exchange(grant_, 0);
        closing_registration_ = registration_;
        closing_session_ = session_;
        deadline_ = Clock::now() + std::chrono::milliseconds(terms_.retire_ms);
        reason_ = reason;
        output_clean_ = !playback_.active();
        const bool loss = replay_->decide(p::AudioFocusState::loss, true);
        const bool stopped = replay_->stop();
        aa_clean_ = playback_.close_streams() && loss && stopped;
        finalize();
    }

    void release_owner() {
        if (watch_) g_bus_unwatch_name(std::exchange(watch_, 0));
        revoke("registration_ended");
        playback_.disconnect();
        replay_.reset();
        owner_.clear();
        history_.clear();
        refusal_.clear();
        want_ = 0;
        barrier_ = ++generation_;
    }

    bool resume() {
        if (!replay_) {
            aa::app::WiredSessionConfig config;
            config.lifecycle.link = link_;
            config.session = aa::core::SessionId{++session_};
            config.on_audio_focus = [this](auto type) { return focus(type); };
            replay_ = std::make_unique<Replay>(playback_, std::move(config));
            if (!replay_->start()) {
                replay_.reset();
                return false;
            }
        }
        barrier_ = 0;
        want_ = ++next_want_;
        return true;
    }

public:
    Service(GDBusConnection* bus, Id incarnation, aa::session::LinkKind link)
        : bus_(bus), incarnation_(incarnation), link_(link),
          playback_(link == aa::session::LinkKind::wired ? 1u : 4u) {}
    ~Service() { release_owner(); }

    void call(const char* sender, std::string_view method, GVariant* args, GDBusMethodInvocation* inv) {
        const auto fail = [&](const char* reason = "StaleState") {
            const auto error = std::string(interface) + ".Error." + reason;
            g_dbus_method_invocation_return_dbus_error(inv, error.c_str(), reason);
        };
        const auto reply = [&](GVariant* value = nullptr) {
            g_dbus_method_invocation_return_value(inv, value);
        };
        if (method == "GetExtendedCapabilities")
            return reply(dictionary({{"resources.mode", "managed"},
                {"resources.incarnation", std::to_string(incarnation_)},
                {"resources.audio", "true"}, {"audio.experimental.pcm", "1"}, {"audio.experimental.retirement", "1"},
                {"audio.experimental.timeline", "2"}}));
        if (method == "RegisterConsumer") {
            const char* name;
            g_variant_get(args, "(&s)", &name);
            if (!owner_.empty() || std::string_view(name) != sender || !authorized(sender))
                return fail("PeerUnauthorized");
            owner_ = sender;
            watch_ = g_bus_watch_name_on_connection(bus_, sender, G_BUS_NAME_WATCHER_FLAGS_NONE,
                nullptr, [](GDBusConnection*, const char*, gpointer data) {
                    static_cast<Service*>(data)->release_owner();
                }, this, nullptr);
            return reply(g_variant_new("(t)", ++registration_));
        }
        if (owner_ != sender) return fail("PeerUnauthorized");
        if (method == "UnregisterConsumer") {
            release_owner();
            return reply();
        }
        if (method == "GetResources") {
            std::string state = "idle";
            if (closing_) state = status().at("state");
            else if (grant_) state = playback_.active() ? "active" : "granted";
            else if (!barrier_ && want_) state = "wanted";
            else if (!barrier_ && !refusal_.empty()) state = "refused";
            return reply(dictionary({{"barrier", std::to_string(barrier_)},
                {"session", std::to_string(replay_ ? session_ : 0)}, {"audio.state", state},
                {"audio.grant", std::to_string(closing_ ? closing_ : grant_)}, {"audio.reason", closing_ ? reason_ : refusal_},
                {"audio.want_id", std::to_string(want_)}}));
        }
        if (method.starts_with("Test")) {
            if (!grant_ || !replay_) return fail();
            if (method == "TestFailNextSend") {
                replay_->fail_next_send();
                return reply();
            }
            if (!playback_.active()) return fail();
            if (method == "TestPump") {
                replay_->pump();
                return reply(g_variant_new("(b)", playback_.available(0)));
            }
            if (method == "TestFocus") {
                unsigned type;
                g_variant_get(args, "(u)", &type);
                if (!replay_->focus(type)) return fail("Replay");
            } else {
                unsigned role, frames;
                Id timestamp, gap;
                g_variant_get(args, "(utut)", &role, &timestamp, &frames, &gap);
                if (role >= 4 && method == "TestStep") {
                    replay_->pump();
                    if (!playback_.healthy() || !replay_->timing(role, timestamp, frames, gap))
                        return fail("MalformedRequest");
                    return reply();
                }
                if (!role || role > 3) return fail("MalformedRequest");
                replay_->pump();
                const auto i = role - 1;
                if (!playback_.available(i) || (!frames && !playback_.drained(i)) ||
                    (frames && !playback_.can_start(i, timestamp))) return fail("Busy");
                // Avoid constructing an arbitrarily large synthetic phone packet.
                if (frames > 2049) {
                    playback_.oversize(i, timestamp, frames);
                    return fail("ProtocolFault");
                }
                playback_.pause_decode(method == "TestBeginDecode");
                if (!replay_->step(role, timestamp, frames, gap)) return fail("Replay");
                if (playback_.faulted()) return fail("ProtocolFault");
                if (method == "TestStep") playback_.pump();
            }
            return reply();
        }

        Id incarnation;
        g_variant_get_child(args, 0, "t", &incarnation);
        if (incarnation != incarnation_) return fail("StaleIncarnation");
        if (method == "ReleaseAll") {
            if (!barrier_) barrier_ = ++generation_;
            want_ = 0;
            refusal_.clear();
            revoke("revoked");
            return reply(g_variant_new("(t)", barrier_));
        }
        if (method == "ResumeGrants") {
            Id generation;
            g_variant_get_child(args, 1, "t", &generation);
            if (generation != generation_) return fail();
            if (barrier_ && !resume()) return fail();
            return reply();
        }
        if (method == "ConfirmAudioRetired") {
            Id grant, session;
            const char* result;
            g_variant_get(args, "(ttt&s)", &incarnation, &grant, &session, &result);
            if (!closing_ || closing_ != grant || closing_session_ != session ||
                closing_registration_ != registration_) return fail();
            const std::string_view proof{result};
            if (proof != "drained" && proof != "cancelled") return fail("MalformedRequest");
            // Bound this attempt without moving the original revoke deadline.
            // A late proof may retry, but a partial drain cannot release the hold.
            const auto until = Clock::now() + std::chrono::milliseconds(terms_.retire_ms);
            if (!playback_.reports(until)) return fail("Busy");
            const auto fields = playback_.status();
            if (proof == "drained" && (fields.at("unknown") != "0" || fields.at("dropped") != "0"))
                return fail();
            output_clean_ = true;
            finalize();
            return reply();
        }
        if (method == "OpenAudio") {
            Id grant, session;
            unsigned version, maximum;
            g_variant_get(args, "(tttuu)", &incarnation, &grant, &session, &version, &maximum);
            if (!grant_ || grant != grant_ || session != session_ || playback_.active()) return fail();
            const auto block = std::min(8192u, maximum) & ~3u;
            if ((version != 1 && version != 2) || block < 64) return fail("MalformedRequest");
            const int fd = playback_.open(block, version);
            if (fd < 0 || !replay_->setup()) {
                // Neither endpoint left the fixture. Only AA owes cleanup proof.
                if (fd >= 0) close(fd);
                playback_.disconnect();
                revoke("hardware_lost");
                return fail("Transport");
            }
            auto* list = g_unix_fd_list_new_from_array(&fd, 1);
            g_dbus_method_invocation_return_value_with_unix_fd_list(
                inv, g_variant_new("(huu)", 0, version, block), list);
            g_object_unref(list);
            return;
        }
        if (method == "ReplyAudioFocus") {
            Id registration, session, grant, request;
            unsigned decision;
            g_variant_get(args, "(tttttu)", &incarnation, &registration, &session, &grant, &request, &decision);
            if (!pending_ || registration != registration_ || session != session_ ||
                grant != grant_ || request != pending_) return fail();
            if (!decision || decision > 7) return fail("MalformedRequest");
            pending_ = 0;
            if (!replay_->decide(static_cast<p::AudioFocusState>(decision), false)) return fail("Transport");
            return reply();
        }

        const char* resource;
        Id number;
        g_variant_get_child(args, 1, "&s", &resource);
        g_variant_get_child(args, 2, "t", &number);
        if (std::string_view(resource) != "audio") return fail("MalformedRequest");
        if (method == "GetGrant") {
            if (number && (number == grant_ || (number == closing_ && closing_registration_ == registration_)))
                return reply(dictionary(status()));
            if (!history_.contains(number)) return fail("MalformedRequest");
            return reply(dictionary(history_.at(number)));
        }
        if (barrier_ || !replay_) return fail();
        if (method == "RevokeResource") {
            if (number && number == closing_ && closing_registration_ == registration_) return reply();
            if (!number || number != grant_) return fail();
            revoke("revoked");
            return reply();
        }
        if (number != want_) return fail();
        if (method == "RefuseResource") {
            const char* reason;
            g_variant_get_child(args, 3, "&s", &reason);
            const std::string_view r{reason};
            if (!want_ || (r != "busy" && r != "user_declined" && r != "not_now" &&
                r != "sleeping" && r != "policy")) return fail("MalformedRequest");
            refusal_ = r;
            want_ = 0;
            return reply();
        }
        Id replaces;
        g_variant_get_child(args, 3, "t", &replaces);
        if (closing_ || replaces != grant_) return fail();
        Terms terms;
        if (!parse_terms(args, terms) || !terms.valid(playback_.window())) return fail("MalformedRequest");
        // Open endpoints must be explicitly revoked and proven retired first.
        if (playback_.active()) return fail();
        revoke("revoked");
        if (closing_) return fail();
        terms_ = terms;
        want_ = 0;
        refusal_.clear();
        playback_.begin_grant(terms_);
        grant_ = ++next_grant_;
        return reply(g_variant_new("(t)", grant_));
    }
};
} // namespace managed

int main(int argc, char** argv) {
    using namespace managed;
    if (argc != 2) return 2;
    const std::string_view mode{argv[1]};
    if (mode != "wired" && mode != "wireless") return 2;
    Id incarnation{};
    if (getrandom(&incarnation, sizeof incarnation, 0) != sizeof incarnation || !incarnation) return 1;
    auto* bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
    auto* info = g_dbus_node_info_new_for_xml(xml, nullptr);
    if (!bus || !info) return 1;
    using aa::session::LinkKind;
    Service service(bus, incarnation, mode == "wired" ? LinkKind::wired : LinkKind::wireless);
    GDBusInterfaceVTable table{};
    table.method_call = [](GDBusConnection*, const char* sender, const char*, const char*,
                           const char* method, GVariant* args, GDBusMethodInvocation* inv, gpointer data) {
        static_cast<Service*>(data)->call(sender, method, args, inv);
    };
    if (!g_dbus_connection_register_object(bus, path, info->interfaces[0], &table,
                                           &service, nullptr, nullptr)) return 1;
    g_dbus_node_info_unref(info);
    std::cout << g_dbus_connection_get_unique_name(bus) << std::endl;
    g_main_loop_run(g_main_loop_new(nullptr, false));
}
