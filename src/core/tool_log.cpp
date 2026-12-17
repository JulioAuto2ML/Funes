// =============================================================================
// src/core/tool_log.cpp — see tool_log.h
// =============================================================================

#include "tool_log.h"
#include "text_utils.h"
#include <algorithm>
#include <cctype>

namespace funes {

namespace {

using nlohmann::json;

bool is_secret_key(std::string key) {
    std::transform(key.begin(), key.end(), key.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    static const char* const kMarkers[] = {
        "password", "passwd", "secret", "token", "api_key", "apikey",
        "authorization", "cookie", "credential", "private_key",
    };
    for (const char* m : kMarkers)
        if (key.find(m) != std::string::npos) return true;
    return false;
}

json redact(const json& j) {
    if (j.is_object()) {
        json out = json::object();
        for (auto it = j.begin(); it != j.end(); ++it)
            out[it.key()] = is_secret_key(it.key()) ? json("***") : redact(it.value());
        return out;
    }
    if (j.is_array()) {
        json out = json::array();
        for (const auto& v : j) out.push_back(redact(v));
        return out;
    }
    return j;
}

// One log line per call: control characters (a multi-line error, a stack
// trace) become spaces.
std::string one_line(std::string s) {
    for (char& c : s)
        if (c == '\n' || c == '\r' || c == '\t') c = ' ';
    return s;
}

std::string clip(std::string s, size_t max_bytes) {
    if (s.size() <= max_bytes) return s;
    truncate_utf8_safe(s, max_bytes);
    return s + "…";
}

// The keys whose values name a capability rather than carry content.
bool is_shown_key(const std::string& key) {
    static const char* const kShown[] = {"agent", "kind", "script", "tool", "mode"};
    for (const char* k : kShown) if (key == k) return true;
    return false;
}

bool is_plain_token(const std::string& s) {
    if (s.empty() || s.size() > 40) return false;
    for (unsigned char c : s)
        if (!(std::isalnum(c) || c == '_' || c == '-' || c == '.' || c == ':')) return false;
    return true;
}

// Host of an http(s) URL, lowercased, or "" when `s` is not one.
std::string url_host(const std::string& s) {
    std::string lower = s.substr(0, 8);
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    size_t start;
    if (lower.rfind("https://", 0) == 0)     start = 8;
    else if (lower.rfind("http://", 0) == 0) start = 7;
    else return "";
    size_t end = s.find_first_of("/?#", start);
    std::string authority = s.substr(start, end == std::string::npos ? std::string::npos : end - start);
    if (const size_t at = authority.rfind('@'); at != std::string::npos) authority = authority.substr(at + 1);
    if (authority.empty() || authority.front() != '[')
        if (const size_t colon = authority.rfind(':'); colon != std::string::npos)
            authority = authority.substr(0, colon);
    std::transform(authority.begin(), authority.end(), authority.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    // A host is a name, not content: anything else (a space, a quote) and the
    // string is treated as plain text.
    for (unsigned char c : authority)
        if (!(std::isalnum(c) || c == '.' || c == '-' || c == '[' || c == ']' || c == ':')) return "";
    return authority;
}

std::string shape(const json& v, const std::string& key, int depth) {
    if (is_secret_key(key)) return "***";
    if (v.is_string()) {
        const std::string& s = v.get_ref<const std::string&>();
        if (is_shown_key(key) && is_plain_token(s)) return s;
        if (const std::string host = url_host(s); !host.empty())
            return "url(" + host + "," + std::to_string(s.size()) + ")";
        return "str(" + std::to_string(s.size()) + ")";
    }
    if (v.is_boolean()) return v.get<bool>() ? "true" : "false";
    if (v.is_number())  return "num";
    if (v.is_null())    return "null";
    if (v.is_array())   return "arr(" + std::to_string(v.size()) + ")";
    if (v.is_object()) {
        if (depth > 0) return "obj(" + std::to_string(v.size()) + ")";
        std::string out = "{";
        bool first = true;
        for (auto it = v.begin(); it != v.end(); ++it) {
            // Keys are the tool's schema, but a model can invent one: keep it
            // short and plain, or show that there was one.
            const std::string k = is_plain_token(it.key()) ? it.key() : "?";
            out += (first ? "" : ",") + k + ":" + shape(it.value(), it.key(), depth + 1);
            first = false;
        }
        return out + "}";
    }
    return "?";
}

} // namespace

std::string tool_args_shape(const json& args, size_t max_bytes) {
    return clip(shape(args, "", 0), max_bytes);
}

json redact_secrets(const json& j) { return redact(j); }

std::string summarize_tool_args(const json& args, size_t max_bytes) {
    return clip(one_line(dump_safe(redact(args))), max_bytes);
}

std::string format_tool_call_line(const std::string& agent, int depth,
                                  const std::string& key,
                                  const std::string& args_summary,
                                  ToolCallOutcome outcome,
                                  const std::string& detail,
                                  size_t max_detail_bytes,
                                  const std::string& usage) {
    std::string line = "[tool] " + agent + " (depth " + std::to_string(depth) + ") "
                     + key + " args=" + args_summary + " → ";
    switch (outcome) {
        case ToolCallOutcome::Ok:               line += "ok"; break;
        case ToolCallOutcome::BudgetRefused:    line += "refused: budget spent"; break;
        case ToolCallOutcome::PermissionDenied: line += "refused: permissions"; break;
        case ToolCallOutcome::RepeatRefused:    line += "refused: identical repeat"; break;
        case ToolCallOutcome::Proposed:         line += "proposed"; break;
        case ToolCallOutcome::Error:
            line += "error: " + clip(one_line(detail), max_detail_bytes);
            break;
    }
    // For the two refusals `detail` names what refused it (which key, which
    // limit) — short and ours, not tool output.
    if (outcome != ToolCallOutcome::Ok && outcome != ToolCallOutcome::Error && !detail.empty())
        line += " (" + clip(one_line(detail), max_detail_bytes) + ")";
    return line + usage + "\n";
}

} // namespace funes
