// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/channels/AvSink.hpp>
#include <chrono>
#include <map>
#include <string>

namespace managed {
using Id = std::uint64_t;
using Fields = std::map<std::string, std::string>;
using Clock = std::chrono::steady_clock;

struct Terms {
    unsigned frames{}, capacity{}, stall_ms{}, retire_ms{};

    bool valid(unsigned window) const {
        // Each role has its own READY window. Reserve full decoded payloads
        // for stereo and both mono channels, even when only one is playing.
        return frames && frames <= 2048 && capacity >= window * frames * 8 &&
               stall_ms && retire_ms;
    }
};

struct Epoch {
    unsigned role{};
    Id submitted{}, sent{}, accepted{}, presented{}, dropped{}, suspected{};
    // Live loss is forbidden. At retirement there can only be one cancelled
    // output suffix, followed by any unknown kernel tail and unsent AA tail.
    bool report(Id a, Id p, Id d, Id first, Id last, bool closing) {
        if (a < accepted || a > sent || p < presented || p > a ||
            d < dropped || d > a - p) return false;
        if (d) {
            if (!closing || first != p || last != p + d || (dropped && p != presented))
                return false;
        } else if (first || last) return false;
        accepted = a;
        presented = p;
        dropped = d;
        return true;
    }
};

struct Ledger {
    static constexpr unsigned limit = 64;
    std::map<Id, Epoch> epochs;
    Fields fault;
    Id acks{}, unsent_records{}, peak{}, queued{}, outstanding{};
    bool eof{}, stalled{};

    Fields describe(bool closing) const {
        Fields fields = fault;
        Id submitted{}, sent{}, accepted{}, presented{}, dropped{};
        for (const auto& [id, e] : epochs) {
            const auto prefix = "epoch." + std::to_string(id) + ".";
            const auto add = [&](const char* key, Id value) {
                fields[prefix + key] = std::to_string(value);
            };
            add("role", e.role);
            add("submitted", e.submitted);
            add("sent", e.sent);
            add("accepted", e.accepted);
            add("presented", e.presented);
            add("dropped", e.dropped);
            add("suspected", e.suspected);
            if (closing) {
                add("discarded", e.dropped + e.submitted - e.sent);
                add("unknown", e.sent - e.presented - e.dropped);
                const auto gap = [&](const char* cause, Id first, Id last) {
                    if (first < last)
                        fields[prefix + cause] = std::to_string(first) + "-" + std::to_string(last);
                };
                gap("output_cancel", e.presented, e.presented + e.dropped);
                gap("unreported", e.presented + e.dropped, e.sent);
                gap("aa_cancel", e.sent, e.submitted);
            }
            submitted += e.submitted;
            sent += e.sent;
            accepted += e.accepted;
            presented += e.presented;
            dropped += e.dropped;
        }
        fields["submitted"] = std::to_string(submitted);
        fields["sent"] = std::to_string(sent);
        fields["accepted"] = std::to_string(accepted);
        fields["presented"] = std::to_string(presented);
        fields["dropped"] = std::to_string(dropped);
        fields["cancelled"] = std::to_string(closing ? submitted - sent : 0);
        if (closing) {
            fields["discarded"] = std::to_string(submitted - sent + dropped);
            fields["unknown"] = std::to_string(sent - presented - dropped);
        }
        fields["acks"] = std::to_string(acks);
        fields["unsent_records"] = std::to_string(unsent_records);
        fields["peak_bytes"] = std::to_string(peak);
        fields["queued_bytes"] = std::to_string(queued);
        fields["outstanding"] = std::to_string(outstanding);
        fields["pressure"] = eof ? "eof" : stalled ? "stall" : "none";
        return fields;
    }
};
} // namespace managed
