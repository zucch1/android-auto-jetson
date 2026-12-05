// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/consumer/gpu/QualificationAllowlist.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <fstream>
#include <map>
#include <sstream>

namespace aa::consumer::gpu {

namespace {

constexpr std::size_t kMaxFileBytes = 64U * 1024U;

std::string_view trim(std::string_view text) {
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front())) != 0) {
        text.remove_prefix(1);
    }
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())) != 0) {
        text.remove_suffix(1);
    }
    return text;
}

template<class Number>
bool number(std::string_view text, Number& value) {
    int base = 10;
    if (text.starts_with("0x") || text.starts_with("0X")) {
        text.remove_prefix(2);
        base = 16;
    }
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value, base);
    return !text.empty() && error == std::errc{} && end == text.data() + text.size();
}

bool range(std::string_view text, std::uint32_t& low, std::uint32_t& high) {
    const auto dash = text.find('-');
    if (dash == std::string_view::npos) {
        if (!number(text, low)) {
            return false;
        }
        high = low;
        return low != 0;
    }
    return number(text.substr(0, dash), low) && number(text.substr(dash + 1), high) && low != 0 && low <= high;
}

std::optional<std::string> build(const std::map<std::string, std::string>& values, LayoutEntry& entry) {
    const auto required = [&values](const char* key) -> std::optional<std::string> {
        const auto found = values.find(key);
        if (found == values.end() || found->second.empty()) {
            return std::nullopt;
        }
        return found->second;
    };
    for (const char* key : {"l4t_release", "multimedia_version", "codec", "bit_depth", "coded_width", "coded_height",
                            "modifier", "pitch_alignment", "allocation_size_exact", "progress_reserve", "fingerprint",
                            "evidence"}) {
        if (!required(key)) {
            return std::string{"missing "} + key;
        }
    }
    entry.l4t_release = *required("l4t_release");
    entry.multimedia_version = *required("multimedia_version");
    entry.fingerprint = *required("fingerprint");
    entry.evidence = *required("evidence");
    const std::string codec = *required("codec");
    if (codec == "h264") {
        entry.codec = protocol::VideoCodec::h264;
    } else if (codec == "h265") {
        entry.codec = protocol::VideoCodec::h265;
    } else {
        return "codec must be h264 or h265";
    }
    unsigned depth = 0;
    if (!number(*required("bit_depth"), depth) || depth != 8) {
        return "bit_depth must be 8";
    }
    entry.bit_depth = 8;
    if (!range(*required("coded_width"), entry.min_coded_width, entry.max_coded_width)
        || !range(*required("coded_height"), entry.min_coded_height, entry.max_coded_height)) {
        return "coded_width/coded_height";
    }
    if (!number(*required("modifier"), entry.modifier) || entry.modifier == kModifierInvalid) {
        return "modifier";
    }
    const auto exact = *required("allocation_size_exact");
    if (exact != "true" && exact != "false") {
        return "allocation_size_exact must be true or false";
    }
    entry.allocation_size_exact = exact == "true";
    if (!number(*required("pitch_alignment"), entry.pitch_alignment)
        || !number(*required("progress_reserve"), entry.progress_reserve)) {
        return "pitch_alignment/progress_reserve";
    }
    const bool fixed = values.count("fixed_plane1_offset") != 0 || values.count("fixed_allocation_size") != 0;
    const auto optional_number = [&values](const char* key, auto& out) {
        const auto found = values.find(key);
        return found != values.end() && number(found->second, out);
    };
    if (fixed) {
        if (!optional_number("fixed_plane1_offset", entry.fixed_plane1_offset)
            || !optional_number("fixed_allocation_size", entry.fixed_allocation_size)
            || values.count("plane1_row_alignment") != 0 || values.count("chroma_row_alignment") != 0
            || values.count("allocation_alignment") != 0) {
            return "fixed offsets need both fixed_ keys and no row or allocation alignment";
        }
    } else if (!optional_number("plane1_row_alignment", entry.plane1_row_alignment)
               || !optional_number("chroma_row_alignment", entry.chroma_row_alignment)
               || !optional_number("allocation_alignment", entry.allocation_alignment)) {
        return "plane1_row_alignment/chroma_row_alignment/allocation_alignment";
    }
    entry.route = DecoderRoute::v4l2;
    entry.fourcc = kFourccNv12;
    entry.plane_count = 2;
    entry.distinct_fds = 1;
    entry.status = EntryStatus::provisional; // never anything else from a file
    if (!derive_layout(entry, entry.max_coded_width, entry.max_coded_height)) {
        return "the entry derives no layout";
    }
    return std::nullopt;
}

const std::vector<std::string_view>& known_keys() {
    static const std::vector<std::string_view> keys{
        "l4t_release",          "multimedia_version",   "codec",
        "bit_depth",            "coded_width",          "coded_height",
        "modifier",             "pitch_alignment",      "plane1_row_alignment",
        "chroma_row_alignment", "allocation_alignment", "fixed_plane1_offset",
        "fixed_allocation_size", "allocation_size_exact", "progress_reserve",
        "fingerprint",          "evidence"};
    return keys;
}

} // namespace

QualificationAllowlist parse_qualification_allowlist(std::string_view text) {
    QualificationAllowlist result;
    const auto fail = [&result](std::size_t line, const std::string& what) {
        result.entries.clear();
        result.error = "line " + std::to_string(line) + ": " + what;
        return result;
    };
    if (text.size() > kMaxFileBytes) {
        return fail(0, "file too large");
    }
    std::optional<std::map<std::string, std::string>> current;
    std::size_t line_number = 0;
    const auto finish = [&]() -> std::optional<std::string> {
        if (!current) {
            return std::nullopt;
        }
        LayoutEntry entry;
        if (auto error = build(*current, entry)) {
            return error;
        }
        result.entries.push_back(std::move(entry));
        current.reset();
        return std::nullopt;
    };
    std::size_t start = 0;
    while (start < text.size()) {
        const auto end = text.find('\n', start);
        const std::string_view line =
            trim(text.substr(start, end == std::string_view::npos ? std::string_view::npos : end - start));
        start = end == std::string_view::npos ? text.size() : end + 1;
        ++line_number;
        if (line_number == 1) {
            if (line != kQualificationAllowlistHeader) {
                return fail(1, "missing header");
            }
            continue;
        }
        if (line.empty() || line.front() == '#') {
            continue;
        }
        if (line == "[entry]") {
            if (auto error = finish()) {
                return fail(line_number, *error);
            }
            current.emplace();
            continue;
        }
        const auto equals = line.find('=');
        if (!current || equals == std::string_view::npos) {
            return fail(line_number, "expected [entry] or key = value");
        }
        const std::string_view key = trim(line.substr(0, equals));
        if (std::find(known_keys().begin(), known_keys().end(), key) == known_keys().end()) {
            return fail(line_number, "unknown key " + std::string{key});
        }
        if (!current->emplace(std::string{key}, std::string{trim(line.substr(equals + 1))}).second) {
            return fail(line_number, "repeated key " + std::string{key});
        }
    }
    if (auto error = finish()) {
        return fail(line_number, *error);
    }
    if (result.entries.empty()) {
        return fail(line_number, "no entry");
    }
    return result;
}

QualificationAllowlist load_qualification_allowlist(const std::string& path) {
    std::ifstream stream{path, std::ios::binary};
    if (!stream) {
        return QualificationAllowlist{{}, "cannot read " + path};
    }
    std::string text(kMaxFileBytes + 1, '\0');
    stream.read(text.data(), static_cast<std::streamsize>(text.size()));
    text.resize(static_cast<std::size_t>(stream.gcount()));
    return parse_qualification_allowlist(text);
}

std::string format_qualification_allowlist(const std::vector<LayoutEntry>& entries) {
    std::ostringstream out;
    out << kQualificationAllowlistHeader << '\n';
    const auto span = [](std::uint32_t low, std::uint32_t high) {
        return low == high ? std::to_string(low) : std::to_string(low) + '-' + std::to_string(high);
    };
    for (const LayoutEntry& entry : entries) {
        std::ostringstream modifier;
        modifier << "0x" << std::hex << entry.modifier;
        out << "[entry]\nl4t_release = " << entry.l4t_release << "\nmultimedia_version = " << entry.multimedia_version
            << "\ncodec = " << (entry.codec == protocol::VideoCodec::h265 ? "h265" : "h264")
            << "\nbit_depth = " << int{entry.bit_depth}
            << "\ncoded_width = " << span(entry.min_coded_width, entry.max_coded_width)
            << "\ncoded_height = " << span(entry.min_coded_height, entry.max_coded_height)
            << "\nmodifier = " << modifier.str() << "\npitch_alignment = " << entry.pitch_alignment;
        if (entry.fixed_plane1_offset != 0) {
            out << "\nfixed_plane1_offset = " << entry.fixed_plane1_offset
                << "\nfixed_allocation_size = " << entry.fixed_allocation_size;
        } else {
            out << "\nplane1_row_alignment = " << entry.plane1_row_alignment
                << "\nchroma_row_alignment = " << entry.chroma_row_alignment
                << "\nallocation_alignment = " << entry.allocation_alignment;
        }
        out << "\nallocation_size_exact = " << (entry.allocation_size_exact ? "true" : "false")
            << "\nprogress_reserve = " << entry.progress_reserve << "\nfingerprint = " << entry.fingerprint
            << "\nevidence = " << entry.evidence << '\n';
    }
    return out.str();
}

} // namespace aa::consumer::gpu
