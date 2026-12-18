// mcp_result.h — the text a model sees for an MCP tools/call result (7.37.3).
//
// A result is {content: [block, ...]}. Funes used to keep content[0] and drop
// the rest, which looked harmless until a list: the Python SDK's FastMCP (1.6,
// as pinned for the WhatsApp server) turns a tool returning a list into one
// text block *per element*, so list_chats, list_messages, search_contacts and
// get_contact_chats each showed the model exactly one chat, message or
// contact, and nothing said the others existed.
//
// Now every text block is kept. When there are several and each is JSON, they
// become one JSON array — the shape the tool returned — rather than lines the
// model has to reassemble; otherwise they are joined by newlines. A block that
// is not text (an image, audio, a resource) is named, not silently dropped.
// An empty content list falls back to `structuredContent`, then to the whole
// result.
#pragma once

#include "text_utils.h"
#include "json.hpp"
#include <string>
#include <vector>

namespace funes {

inline std::string mcp_result_text(const nlohmann::json& result) {
    if (!result.is_object() || !result.contains("content") || !result["content"].is_array())
        return dump_safe(result);
    const auto& content = result["content"];

    std::vector<std::string> texts;
    std::vector<std::string> omitted;
    for (const auto& block : content) {
        if (block.is_object() && block.contains("text") && block["text"].is_string()) {
            texts.push_back(block["text"].get<std::string>());
        } else {
            std::string type = "unknown";
            if (block.is_object() && block.contains("type") && block["type"].is_string())
                type = block["type"].get<std::string>();
            omitted.push_back("[" + type + " content not shown]");
        }
    }

    if (texts.empty() && omitted.empty()) {
        if (result.contains("structuredContent")) return dump_safe(result["structuredContent"]);
        return dump_safe(result);
    }

    std::string out;
    if (texts.size() == 1) {
        out = texts.front();
    } else if (texts.size() > 1) {
        nlohmann::json arr = nlohmann::json::array();
        bool all_json = true;
        for (const auto& t : texts) {
            auto v = nlohmann::json::parse(t, nullptr, /*allow_exceptions=*/false);
            if (v.is_discarded()) { all_json = false; break; }
            arr.push_back(std::move(v));
        }
        if (all_json) {
            out = dump_safe(arr);
        } else {
            for (size_t i = 0; i < texts.size(); ++i) {
                if (i) out += "\n";
                out += texts[i];
            }
        }
    }
    for (const auto& o : omitted) {
        if (!out.empty()) out += "\n";
        out += o;
    }
    return out;
}

} // namespace funes
