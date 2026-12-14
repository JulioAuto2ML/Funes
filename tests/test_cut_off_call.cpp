// =============================================================================
// tests/test_cut_off_call.cpp — a tool call the reply limit cut in half
// =============================================================================
// 2026-12-14: funes rewrote an ~11 KB report as one write_file call; its
// replies stop at 4096 tokens, so ten calls in a row ended mid-argument. The
// client turned each into `{}`, write_file said "Missing 'path' argument",
// and the model never learned why. This checks that the client notices the
// cut on every provider path, and what the model is told instead.
// See core/cut_off_call.h.

#include "cut_off_call.h"
#include "httplib.h"
#include "llm_client.h"
#include <iostream>
#include <thread>

using json = nlohmann::json;

#define CHECK(cond) do { \
    if (!(cond)) { \
        std::cerr << "FAILED at " << __FILE__ << ":" << __LINE__ << " — " #cond "\n"; \
        return 1; \
    } \
} while (0)

namespace {

struct MockServer {
    httplib::Server srv;
    std::thread th;
    int port = 0;

    void start(const std::string& path, const std::string& body, const std::string& type) {
        srv.Post(path.c_str(), [body, type](const httplib::Request&, httplib::Response& res) {
            res.set_content(body, type);
        });
        port = srv.bind_to_any_port("127.0.0.1");
        th = std::thread([this] { srv.listen_after_bind(); });
        for (int i = 0; i < 50 && !srv.is_running(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    std::string url() const { return "http://127.0.0.1:" + std::to_string(port); }
    ~MockServer() { srv.stop(); if (th.joinable()) th.join(); }
};

bool mentions(const std::string& s, const std::string& n) { return s.find(n) != std::string::npos; }

std::vector<ChatMessage> ask() {
    ChatMessage m; m.role = "user"; m.content = "write the report";
    return {m};
}

const std::string kCut = R"({"path":"informe.md","content":"# Informe\n\nLargo)";

std::string sse(const std::vector<json>& events) {
    std::string out;
    for (const auto& e : events) out += "data: " + e.dump() + "\n\n";
    return out;
}

int test_openai_complete() {
    MockServer mock;
    json resp = {{"choices", {{{"finish_reason", "length"}, {"message", {
        {"role", "assistant"}, {"content", nullptr},
        {"tool_calls", {{{"id", "c1"}, {"type", "function"},
                         {"function", {{"name", "write_file"}, {"arguments", kCut}}}}}}}}}}}};
    mock.start("/v1/chat/completions", resp.dump(), "application/json");
    LLMClient client(mock.url(), "", "m", "openai");
    auto out = client.complete(ask());
    CHECK(out.cut_off);
    CHECK(out.tool_calls.size() == 1);
    CHECK(out.tool_calls[0].name == "write_file");
    CHECK(out.tool_calls[0].unreadable);
    CHECK(out.tool_calls[0].arguments == json::object());
    return 0;
}

int test_openai_complete_whole_call_is_readable() {
    MockServer mock;
    json resp = {{"choices", {{{"finish_reason", "tool_calls"}, {"message", {
        {"role", "assistant"}, {"content", nullptr},
        {"tool_calls", {{{"id", "c1"}, {"type", "function"},
                         {"function", {{"name", "write_file"},
                                       {"arguments", R"({"path":"a.md","content":"x"})"}}}}}}}}}}}};
    mock.start("/v1/chat/completions", resp.dump(), "application/json");
    LLMClient client(mock.url(), "", "m", "openai");
    auto out = client.complete(ask());
    CHECK(!out.cut_off);
    CHECK(out.tool_calls.size() == 1);
    CHECK(!out.tool_calls[0].unreadable);
    CHECK(out.tool_calls[0].arguments["path"] == "a.md");
    return 0;
}

int test_openai_stream() {
    MockServer mock;
    const std::string half1 = kCut.substr(0, 20), half2 = kCut.substr(20);
    std::string body = sse({
        {{"choices", {{{"delta", {{"tool_calls", {{{"index", 0}, {"id", "c1"},
            {"function", {{"name", "write_file"}, {"arguments", half1}}}}}}}}}}}},
        {{"choices", {{{"delta", {{"tool_calls", {{{"index", 0},
            {"function", {{"arguments", half2}}}}}}}}}}}},
        {{"choices", {{{"delta", json::object()}, {"finish_reason", "length"}}}}},
    }) + "data: [DONE]\n\n";
    mock.start("/v1/chat/completions", body, "text/event-stream");
    LLMClient client(mock.url(), "", "m", "openai");
    auto out = client.complete(ask(), json::array(), [](const std::string&) {});
    CHECK(out.cut_off);
    CHECK(out.tool_calls.size() == 1);
    CHECK(out.tool_calls[0].unreadable);
    return 0;
}

int test_anthropic_complete() {
    MockServer mock;
    // What arrived of an interrupted tool_use input is not marked broken by
    // the API, so the last block is taken as the one the limit cut.
    json resp = {{"stop_reason", "max_tokens"}, {"content", {
        {{"type", "tool_use"}, {"id", "t1"}, {"name", "write_file"},
         {"input", {{"path", "informe.md"}}}}}}};
    mock.start("/v1/messages", resp.dump(), "application/json");
    LLMClient client(mock.url(), "k", "m", "anthropic");
    auto out = client.complete(ask());
    CHECK(out.cut_off);
    CHECK(out.tool_calls.size() == 1);
    CHECK(out.tool_calls[0].unreadable);
    return 0;
}

int test_anthropic_stream() {
    MockServer mock;
    std::string body = sse({
        {{"type", "message_start"}, {"message", {{"usage", {{"input_tokens", 10}}}}}},
        {{"type", "content_block_start"}, {"index", 0},
         {"content_block", {{"type", "tool_use"}, {"id", "t1"}, {"name", "write_file"}}}},
        {{"type", "content_block_delta"}, {"index", 0},
         {"delta", {{"type", "input_json_delta"}, {"partial_json", kCut}}}},
        {{"type", "message_delta"}, {"delta", {{"stop_reason", "max_tokens"}}},
         {"usage", {{"output_tokens", 4096}}}},
    });
    mock.start("/v1/messages", body, "text/event-stream");
    LLMClient client(mock.url(), "k", "m", "anthropic");
    auto out = client.complete(ask(), json::array(), [](const std::string&) {});
    CHECK(out.cut_off);
    CHECK(out.tool_calls.size() == 1);
    CHECK(out.tool_calls[0].unreadable);
    return 0;
}

int test_messages() {
    using namespace funes;
    CHECK(cut_off_part_chars(4096) == 8000);
    CHECK(cut_off_part_chars(2048) == 4000);
    CHECK(cut_off_part_chars(100) == 1000);
    CHECK(cut_off_part_chars(0) == 1000);

    // write_file: told why, told it will happen again, told to use append.
    const std::string w = unreadable_call_message("write_file", true, 4096);
    CHECK(mentions(w, "4096 tokens"));
    CHECK(mentions(w, "did not run"));
    CHECK(mentions(w, "append=true"));
    CHECK(mentions(w, "8000 characters"));
    // It must not hand the model overwrite=true: replacing an existing file
    // is the person's choice (file_tools.cpp), not the cut's.
    CHECK(!mentions(w, "overwrite=true"));

    // Any other tool: send less.
    const std::string d = unreadable_call_message("delegate_to_agent", true, 4096);
    CHECK(mentions(d, "delegate_to_agent"));
    CHECK(!mentions(d, "append"));
    CHECK(mentions(d, "8000 characters"));

    // Not cut off, just malformed: no talk of limits.
    const std::string m = unreadable_call_message("write_file", false, 4096);
    CHECK(mentions(m, "not a JSON object"));
    CHECK(!mentions(m, "tokens"));
    return 0;
}

} // namespace

int main() {
    if (test_messages()) return 1;
    if (test_openai_complete()) return 1;
    if (test_openai_complete_whole_call_is_readable()) return 1;
    if (test_openai_stream()) return 1;
    if (test_anthropic_complete()) return 1;
    if (test_anthropic_stream()) return 1;
    std::cout << "cut_off_call: all tests passed\n";
    return 0;
}
