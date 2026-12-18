// tests/test_mcp_result.cpp — every block of an MCP result reaches the model
// (mcp_result.h, 7.37.3). The shapes are what FastMCP 1.6 — the version the
// WhatsApp server pins — sends for a tool returning a list: one text block per
// element. Before, the model saw the first chat of list_chats and nothing else.

#include "mcp_result.h"
#include <iostream>

using nlohmann::json;

#define CHECK(cond) do { \
    if (!(cond)) { \
        std::cerr << "FAILED at " << __FILE__ << ":" << __LINE__ << " — " #cond "\n"; \
        return 1; \
    } \
} while (0)

static json text(const std::string& t) { return {{"type", "text"}, {"text", t}}; }

int main() {
    using funes::mcp_result_text;

    // One block: its text, untouched (not re-serialised).
    CHECK(mcp_result_text({{"content", json::array({text("hola")})}}) == "hola");
    CHECK(mcp_result_text({{"content", json::array({text("{\"a\": 1}")})}}) == "{\"a\": 1}");

    // A list, FastMCP-style: three JSON blocks become one JSON array, in order.
    {
        const json r = {{"content", json::array({text("{\"a\": 1}"), text("{\"a\": 2}"),
                                                 text("{\"a\": 3}")})}};
        const json back = json::parse(mcp_result_text(r));
        CHECK(back.is_array());
        CHECK(back.size() == 3);
        CHECK(back[0]["a"] == 1 && back[2]["a"] == 3);
    }

    // Several blocks, not all JSON: every text, one per line.
    {
        const std::string s = mcp_result_text(
            {{"content", json::array({text("first"), text("{\"b\": 2}"), text("third")})}});
        CHECK(s == "first\n{\"b\": 2}\nthird");
    }

    // A non-text block is named, never silently dropped.
    {
        const std::string s = mcp_result_text(
            {{"content", json::array({text("caption"),
                                      json{{"type", "image"}, {"data", "AAAA"},
                                           {"mimeType", "image/png"}}})}});
        CHECK(s.find("caption") == 0);
        CHECK(s.find("[image content not shown]") != std::string::npos);
        CHECK(s.find("AAAA") == std::string::npos);
    }

    // Empty content: structuredContent, else the whole result.
    {
        const json r = {{"content", json::array()}, {"structuredContent", {{"result", {1, 2}}}}};
        CHECK(json::parse(mcp_result_text(r))["result"].size() == 2);
        const std::string s = mcp_result_text({{"content", json::array()}});
        CHECK(s.find("content") != std::string::npos);
    }

    // No content field at all: the result as JSON, as before.
    CHECK(json::parse(mcp_result_text({{"x", 1}}))["x"] == 1);

    std::cout << "mcp_result: all tests passed\n";
    return 0;
}
