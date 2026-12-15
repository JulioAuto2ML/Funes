// =============================================================================
// tests/test_delegation.cpp — delegate_to_agent validation
// =============================================================================
// Covers the validation surface that doesn't need a live LLM backend, and (with
// a recording mock model) what a specialist is and is not shown
// (missing args, self-delegation, unknown agent). The full success path —
// including that persist=false keeps a delegated sub-call out of session
// history — is exercised end-to-end in tests/integration.sh against the
// mock LLM, since it requires actually running a sub-agent's tool loop.

#include "agent.h"
#include "httplib.h"
#include "tools.h"
#include <filesystem>
#include <iostream>
#include <mutex>
#include <thread>

namespace fs = std::filesystem;

#define CHECK(cond) do { \
    if (!(cond)) { \
        std::cerr << "FAILED at " << __FILE__ << ":" << __LINE__ << " — " #cond "\n"; \
        return 1; \
    } \
} while (0)

int test_validation() {
    fs::path db = fs::temp_directory_path() / "funes_test_delegation.db";
    fs::remove(db);
    MemoryStore memory(db.string(), nullptr);
    AgentDefaults defaults;

    auto find_agent = [](const std::string& name) -> AgentConfig {
        AgentConfig cfg;
        if (name == "researcher") { cfg.name = "researcher"; cfg.system_prompt = "You research."; }
        return cfg;  // empty name for anything else — "not found"
    };
    auto list_agent_names = [] { return std::vector<std::string>{"funes", "researcher"}; };

    ToolRegistry reg;
    register_delegation_tool(reg, memory, defaults, find_agent, list_agent_names);
    CHECK(reg.has("delegate_to_agent"));

    ToolContext ctx{"funes", "s1"};

    auto missing_agent = reg.call("delegate_to_agent", {{"task", "do something"}}, ctx);
    CHECK(missing_agent.error);

    auto missing_task = reg.call("delegate_to_agent", {{"agent", "researcher"}}, ctx);
    CHECK(missing_task.error);

    auto self_delegate = reg.call("delegate_to_agent",
        {{"agent", "funes"}, {"task", "do something"}}, ctx);
    CHECK(self_delegate.error);
    CHECK(self_delegate.text.find("yourself") != std::string::npos);

    auto unknown = reg.call("delegate_to_agent",
        {{"agent", "ghost"}, {"task", "do something"}}, ctx);
    CHECK(unknown.error);
    CHECK(unknown.text.find("Unknown agent") != std::string::npos);
    CHECK(unknown.text.find("researcher") != std::string::npos);  // lists available agents

    return 0;
}

// A model that answers every request with plain text, keeping each request
// body it was sent.
struct RecordingLLM {
    httplib::Server srv;
    std::thread th;
    int port = 0;
    std::mutex mu;
    std::vector<std::string> bodies;

    RecordingLLM() {
        srv.Post("/v1/chat/completions", [this](const httplib::Request& req, httplib::Response& res) {
            { std::lock_guard<std::mutex> lock(mu); bodies.push_back(req.body); }
            const nlohmann::json msg = {{"role", "assistant"}, {"content", "Specialist answer."}};
            res.set_content(nlohmann::json({{"choices", {{{"message", msg}}}}}).dump(),
                            "application/json");
        });
        port = srv.bind_to_any_port("127.0.0.1");
        th = std::thread([this] { srv.listen_after_bind(); });
        for (int i = 0; i < 50 && !srv.is_running(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    ~RecordingLLM() { srv.stop(); if (th.joinable()) th.join(); }
};

// "The task string must be fully self-contained — the specialist never sees
// the calling conversation" (CLAUDE.md). It did: a Persist::None run skipped
// the summary but still loaded the session's recent turns, and a delegated
// run shares the caller's session — so the specialist got the conversation
// (7.32.1). And so did a scheduled job, from its own session's older turns.
int test_specialist_does_not_see_the_conversation() {
    RecordingLLM llm;
    fs::path db = fs::temp_directory_path() / "funes_test_delegation_turns.db";
    fs::remove(db);
    {
        MemoryStore memory(db.string(), nullptr);
        memory.append_turn(1, "s1", "funes", "user", "PRIVATE-EARLIER-TURN my bank pin is 4321");
        memory.append_turn(1, "s1", "funes", "assistant", "PRIVATE-EARLIER-REPLY noted");

        AgentDefaults defaults;
        defaults.llm_url = "http://127.0.0.1:" + std::to_string(llm.port);
        auto find_agent = [](const std::string& name) -> AgentConfig {
            AgentConfig cfg;
            if (name == "researcher" || name == "funes") {
                cfg.name = name;
                cfg.system_prompt = "You help.";
                cfg.tools = {"recall"};
            }
            return cfg;
        };
        auto list_agent_names = [] { return std::vector<std::string>{"funes", "researcher"}; };
        ToolRegistry reg;
        register_delegation_tool(reg, memory, defaults, find_agent, list_agent_names);

        ToolContext ctx{"funes", "s1", "", "", 1};
        auto r = reg.call("delegate_to_agent",
                          {{"agent", "researcher"}, {"task", "SELF-CONTAINED-TASK"}}, ctx);
        CHECK(!r.error);
        std::lock_guard<std::mutex> lock(llm.mu);
        CHECK(!llm.bodies.empty());
        for (const auto& b : llm.bodies) {
            CHECK(b.find("SELF-CONTAINED-TASK") != std::string::npos);
            CHECK(b.find("PRIVATE-EARLIER") == std::string::npos);
        }
        // And the caller's turns are still there, untouched.
        CHECK(memory.recent_turns(1, "s1", 10).size() == 2);
    }
    fs::remove(db);
    return 0;
}

// A model that, as agent `a` or `b`, delegates to the other once and then
// answers — the loop a depth cap alone lets run to its limit.
struct PingPongLLM {
    httplib::Server srv;
    std::thread th;
    int port = 0;
    std::mutex mu;
    std::vector<std::string> bodies;

    PingPongLLM() {
        srv.Post("/v1/chat/completions", [this](const httplib::Request& req, httplib::Response& res) {
            { std::lock_guard<std::mutex> lock(mu); bodies.push_back(req.body); }
            const auto body = nlohmann::json::parse(req.body);
            const std::string sys = body["messages"][0].value("content", "");
            bool answered = false;
            for (const auto& m : body["messages"]) answered |= m.value("role", "") == "tool";
            nlohmann::json msg = {{"role", "assistant"}, {"content", nullptr}};
            if (answered) {
                msg["content"] = "done";
            } else {
                const std::string other = sys.find("AGENT-A") != std::string::npos ? "b" : "a";
                msg["tool_calls"] = nlohmann::json::array({{
                    {"id", "c1"}, {"type", "function"},
                    {"function", {{"name", "delegate_to_agent"},
                                  {"arguments", nlohmann::json({{"agent", other},
                                                                {"task", "ping"}}).dump()}}}}});
            }
            res.set_content(nlohmann::json({{"choices", {{{"message", msg}}}}}).dump(),
                            "application/json");
        });
        port = srv.bind_to_any_port("127.0.0.1");
        th = std::thread([this] { srv.listen_after_bind(); });
        for (int i = 0; i < 50 && !srv.is_running(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    ~PingPongLLM() { srv.stop(); if (th.joinable()) th.join(); }
};

// Self-delegation was refused, but only the direct kind: a → b → a ran,
// and so on until the depth cap (7.32.1). An agent already in the chain is
// now refused by name, the way a direct self-delegation is.
int test_a_delegation_cycle_is_refused() {
    PingPongLLM llm;
    fs::path db = fs::temp_directory_path() / "funes_test_delegation_cycle.db";
    fs::remove(db);
    {
        MemoryStore memory(db.string(), nullptr);
        AgentDefaults defaults;
        defaults.llm_url = "http://127.0.0.1:" + std::to_string(llm.port);
        auto find_agent = [](const std::string& name) -> AgentConfig {
            AgentConfig cfg;
            if (name == "a" || name == "b") {
                cfg.name = name;
                cfg.system_prompt = name == "a" ? "AGENT-A" : "AGENT-B";
                cfg.tools = {"delegate_to_agent"};
            }
            return cfg;
        };
        auto list_agent_names = [] { return std::vector<std::string>{"a", "b"}; };
        ToolRegistry reg;
        register_delegation_tool(reg, memory, defaults, find_agent, list_agent_names);

        ToolContext ctx{"a", "s1", "", "", 1};
        auto r = reg.call("delegate_to_agent", {{"agent", "b"}, {"task", "ping"}}, ctx);
        CHECK(!r.error);
        std::lock_guard<std::mutex> lock(llm.mu);
        int runs_as_a = 0;
        bool told_why = false;
        for (const auto& b : llm.bodies) {
            if (b.find("AGENT-A") != std::string::npos) ++runs_as_a;
            told_why |= b.find("already in this delegation chain") != std::string::npos;
        }
        CHECK(runs_as_a == 0);   // b's call back to a never started a run
        CHECK(told_why);
    }
    fs::remove(db);
    return 0;
}

int main() {
    int rc = 0;
    rc |= test_validation();
    rc |= test_specialist_does_not_see_the_conversation();
    rc |= test_a_delegation_cycle_is_refused();
    if (rc == 0) std::cout << "test_delegation: all tests passed\n";
    return rc;
}
