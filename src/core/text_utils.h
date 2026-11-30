// =============================================================================
// src/core/text_utils.h — binary-safe text helpers
// =============================================================================
// nlohmann::json::dump() throws on invalid UTF-8 by default. Any tool that
// reads bytes it didn't produce itself (read_file, an uploaded attachment)
// can hand back something that isn't valid text, which would otherwise crash
// the SSE stream or the LLM request body. These two helpers keep that content
// out of the JSON path instead of trying to sanitize it after the fact.

#pragma once
#include "json.hpp"
#include <string>

namespace funes {

// True if `data` has no embedded NUL bytes and is well-formed UTF-8 — i.e.
// safe to treat as text. A conservative heuristic: legitimate text in a
// non-UTF-8 encoding will also read as "not text" here, which is the safe
// failure direction (report as binary rather than risk a crash downstream).
bool looks_like_text(const std::string& data);

// Truncates `s` to at most `max_bytes`, trimming a few extra bytes if needed
// so the cut doesn't land in the middle of a multi-byte UTF-8 sequence.
void truncate_utf8_safe(std::string& s, size_t max_bytes);

// Sniffs magic bytes rather than trusting a filename — returns the mime type
// for a recognized image format, or "" if `data` isn't one.
std::string detect_image_mime(const std::string& data);

// Extension-based image mime type — returns "" for non-image extensions.
// Used where reading the file content just to sniff magic bytes is too
// expensive (e.g. directory listings).
std::string detect_image_mime_by_ext(const std::string& filename);

// json::dump() throws on invalid UTF-8 by default (json::type_error.316).
// Most values built from the model's own output are already guaranteed
// valid (they came from a successful json::parse upstream), but anything
// carrying a native tool's or MCP server's raw text — a ToolResult, a tool
// result folded into a ChatMessage, an SSE payload — isn't. Use this instead
// of a bare `.dump()` anywhere that text might reach: invalid sequences are
// replaced with U+FFFD instead of throwing, so a bad byte degrades the
// content instead of crashing the request.
inline std::string dump_safe(const nlohmann::json& j) {
    return j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

// A string field from JSON that came from outside this process — an API
// response, a file on disk, a model's tool arguments.
//
// nlohmann's obj.value(key, default) only falls back to the default when the
// key is ABSENT. A key that is present and null throws type_error.302, which
// is how harvest_candidates died for two days on Tavily results carrying
// "published_date": null — a shape that is perfectly legal JSON and entirely
// outside our control. Anything that is not a string reads as the default.
std::string json_string(const nlohmann::json& obj, const char* key,
                        const std::string& def = "");

// The same, for a number or a flag in a model's tool arguments. A model sends
// 4 as "4" often enough that obj.value(key, 0) — which throws type_error.302 on
// a string — took publish_issue down on 2026-11-26 ("type must be number, but
// is string"), and the Spanish issue never went out. A number, or a string that
// is exactly one (surrounding spaces allowed), reads as itself; true/false,
// 1/0 and "true"/"false"/"1"/"0" read as a flag. Anything else — null, a word,
// out of range — reads as the default.
int  json_int(const nlohmann::json& obj, const char* key, int def);
bool json_bool(const nlohmann::json& obj, const char* key, bool def);

} // namespace funes
