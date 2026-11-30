// =============================================================================
// src/core/text_utils.cpp — binary-safe text helpers
// =============================================================================

#include "text_utils.h"
#include <cctype>
#include <limits>
#include <charconv>

namespace funes {

bool looks_like_text(const std::string& data) {
    size_t i = 0;
    const size_t n = data.size();
    while (i < n) {
        const unsigned char c = static_cast<unsigned char>(data[i]);
        if (c == 0) return false;

        size_t extra;
        if      ((c & 0x80) == 0x00) extra = 0;  // ASCII
        else if ((c & 0xE0) == 0xC0) extra = 1;  // 2-byte sequence
        else if ((c & 0xF0) == 0xE0) extra = 2;  // 3-byte sequence
        else if ((c & 0xF8) == 0xF0) extra = 3;  // 4-byte sequence
        else return false;                        // stray continuation/invalid lead byte

        if (i + extra >= n) return false;
        for (size_t j = 1; j <= extra; ++j) {
            const unsigned char cont = static_cast<unsigned char>(data[i + j]);
            if ((cont & 0xC0) != 0x80) return false;
        }
        i += extra + 1;
    }
    return true;
}

void truncate_utf8_safe(std::string& s, size_t max_bytes) {
    if (s.size() <= max_bytes) return;
    s.resize(max_bytes);
    if (s.empty()) return;

    // Walk back from the end over continuation bytes (at most 3 — the
    // longest UTF-8 sequence has 3) to find where the last sequence starts.
    size_t seq_start = s.size() - 1;
    size_t cont = 0;
    while (cont < 3 && seq_start > 0
           && (static_cast<unsigned char>(s[seq_start]) & 0xC0) == 0x80) {
        --seq_start;
        ++cont;
    }

    const unsigned char lead = static_cast<unsigned char>(s[seq_start]);
    size_t expected_len;
    if      ((lead & 0x80) == 0x00) expected_len = 1;  // ASCII
    else if ((lead & 0xE0) == 0xC0) expected_len = 2;
    else if ((lead & 0xF0) == 0xE0) expected_len = 3;
    else if ((lead & 0xF8) == 0xF0) expected_len = 4;
    else expected_len = 0;  // stray continuation byte with no lead in reach

    // Only drop the trailing sequence if the cut actually landed inside it —
    // a sequence that completes exactly at max_bytes must be kept whole.
    const size_t have_len = s.size() - seq_start;
    if (expected_len == 0 || have_len < expected_len) s.resize(seq_start);
}

std::string detect_image_mime(const std::string& data) {
    auto starts_with = [&](size_t offset, std::initializer_list<unsigned char> bytes) {
        if (data.size() < offset + bytes.size()) return false;
        size_t i = offset;
        for (unsigned char b : bytes)
            if (static_cast<unsigned char>(data[i++]) != b) return false;
        return true;
    };

    if (starts_with(0, {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A})) return "image/png";
    if (starts_with(0, {0xFF, 0xD8, 0xFF}))                           return "image/jpeg";
    if (starts_with(0, {'G', 'I', 'F', '8', '7', 'a'})
        || starts_with(0, {'G', 'I', 'F', '8', '9', 'a'}))            return "image/gif";
    if (starts_with(0, {'R', 'I', 'F', 'F'}) && starts_with(8, {'W', 'E', 'B', 'P'}))
        return "image/webp";
    return "";
}


std::string detect_image_mime_by_ext(const std::string& filename) {
    auto dot = filename.rfind('.');
    if (dot == std::string::npos) return "";
    std::string ext = filename.substr(dot);
    for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (ext == ".png")                return "image/png";
    if (ext == ".jpg" || ext == ".jpeg") return "image/jpeg";
    if (ext == ".gif")                return "image/gif";
    if (ext == ".webp")               return "image/webp";
    if (ext == ".svg")                return "image/svg+xml";
    return "";
}

std::string json_string(const nlohmann::json& obj, const char* key,
                        const std::string& def) {
    if (!obj.is_object()) return def;
    auto it = obj.find(key);
    if (it == obj.end() || !it->is_string()) return def;
    return it->get<std::string>();
}

int json_int(const nlohmann::json& obj, const char* key, int def) {
    if (!obj.is_object()) return def;
    auto it = obj.find(key);
    if (it == obj.end()) return def;
    if (it->is_number_integer() || it->is_number_float()) {
        const double d = it->get<double>();
        if (d < std::numeric_limits<int>::min() || d > std::numeric_limits<int>::max())
            return def;
        return static_cast<int>(d);
    }
    if (!it->is_string()) return def;
    const std::string& s = it->get_ref<const std::string&>();
    const size_t b = s.find_first_not_of(" \t");
    if (b == std::string::npos) return def;
    const size_t e = s.find_last_not_of(" \t");
    const std::string t = s.substr(b, e - b + 1);
    int v = 0;
    const auto [end, ec] = std::from_chars(t.data(), t.data() + t.size(), v);
    if (ec != std::errc() || end != t.data() + t.size()) return def;
    return v;
}

bool json_bool(const nlohmann::json& obj, const char* key, bool def) {
    if (!obj.is_object()) return def;
    auto it = obj.find(key);
    if (it == obj.end()) return def;
    if (it->is_boolean()) return it->get<bool>();
    if (it->is_number_integer()) {
        const auto n = it->get<int64_t>();
        return n == 0 ? false : n == 1 ? true : def;
    }
    if (!it->is_string()) return def;
    std::string s = it->get<std::string>();
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (s == "true" || s == "1")  return true;
    if (s == "false" || s == "0") return false;
    return def;
}

} // namespace funes
