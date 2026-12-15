// =============================================================================
// src/core/tools/delegation.cpp — delegate_to_agent native tool
// =============================================================================
// Lets the orchestrating agent (funes) hand a task to a specialist persona
// (operator, researcher, …) and get back a single answer, the same way it
// would call any other tool. The specialist runs black-box: its own
// tool_call/tool_result/delta events are not streamed to the UI, and its
// task/answer are never persisted as a separate turn (see FunesAgent::run's
// `persist` parameter) — only the orchestrator's own turn shows up in the
// visible conversation and the session list.
//
// Only funes gets this tool (see agents/funes.yaml) — specialists are leaf
// workers by convention, so there's normally no recursion. The depth guard
// below is defense in depth in case a future custom agent (built via
// agent-builder) is ever given this tool too.
//
// The answer comes back inline, whole: the specialist's run is limited to what
// fits in the caller's window (core/answer_size.h), so the tool is registered
// inline_result. Until 7.30 a long answer was stored like any other big tool
// output and the caller paged through it with read_result — and in an 8K
// window the context budget dropped each page before the next, so funes
// relayed a comparison it had only seen in pieces, inventing the rest.

#include "../agent.h"
#include "../agent_roster.h"
#include "../answer_size.h"
#include "../tools.h"
#include "../run_outcome.h"
#include <algorithm>
#include <iostream>
#include <sstream>
#include <vector>

namespace {

// Three nested delegations, not two (7.32.1 settled the docs on the code):
// the VoC pipeline uses all three — funes → voc-researcher → council-chair →
// council-panelist — and a cap of two would fail it at the last hop.
constexpr int kMaxDelegationDepth = 3;
thread_local int g_delegation_depth = 0;
// The agents that are waiting on a delegation further down this thread's
// chain. Self-delegation alone was refused, so a → b → a ran until the depth
// cap stopped it (7.32.1).
thread_local std::vector<std::string> g_delegation_chain;

ToolResult delegate_handler(ToolRegistry& reg, MemoryStore& memory, const AgentDefaults& defaults,
                            const std::function<AgentConfig(const std::string&)>& find_agent,
                            const std::function<std::vector<std::string>()>& list_agent_names,
                            const json& args, const ToolContext& ctx) {
    if (!args.contains("agent") || !args["agent"].is_string() || args["agent"].get<std::string>().empty())
        return {"Missing 'agent' argument", true};
    if (!args.contains("task") || !args["task"].is_string() || args["task"].get<std::string>().empty())
        return {"Missing 'task' argument", true};

    const std::string agent_name = args["agent"].get<std::string>();
    const std::string task = args["task"].get<std::string>();

    std::cerr << "[delegate] " << ctx.agent << " → " << agent_name
              << " (depth " << g_delegation_depth << ")"
              << " task=" << task.substr(0, 120) << (task.size() > 120 ? "…" : "") << "\n";

    if (agent_name == ctx.agent) {
        std::cerr << "[delegate] REFUSED: self-delegation\n";
        return {"Refusing to delegate to yourself ('" + agent_name + "').", true};
    }

    if (std::find(g_delegation_chain.begin(), g_delegation_chain.end(), agent_name)
        != g_delegation_chain.end()) {
        std::cerr << "[delegate] REFUSED: cycle back to '" << agent_name << "'\n";
        return {"Refusing to delegate to '" + agent_name + "': it is already in this delegation "
                "chain, waiting on this answer. Do the task yourself, or answer with what you "
                "have.", true};
    }

    AgentConfig target = find_agent(agent_name);
    if (target.name.empty()) {
        std::ostringstream oss;
        oss << "Unknown agent '" << agent_name << "'. Available: ";
        auto names = list_agent_names();
        for (size_t i = 0; i < names.size(); ++i) {
            if (i) oss << ", ";
            oss << names[i];
        }
        std::cerr << "[delegate] REFUSED: unknown agent '" << agent_name << "'\n";
        return {oss.str(), true};
    }

    // An agent allowlist has to cover delegation as well as /api/chat, or it
    // isn't a restriction at all: `funes` is reachable by everyone, and it
    // would happily hand the task to the specialist on the user's behalf.
    if (!ctx.permissions.allows_agent(target.name)) {
        std::cerr << "[delegate] REFUSED: user " << ctx.user_id
                  << " not permitted to use agent '" << target.name << "'\n";
        return {funes::delegation_refusal(target.name, target.shared_identity), true};
    }

    if (g_delegation_depth >= kMaxDelegationDepth) {
        std::cerr << "[delegate] REFUSED: depth limit (" << kMaxDelegationDepth << ")\n";
        return {"Delegation depth limit reached — refusing to delegate further from '" +
                agent_name + "'.", true};
    }

    struct DepthGuard {
        ~DepthGuard() { --g_delegation_depth; g_delegation_chain.pop_back(); }
    } depth_guard;
    ++g_delegation_depth;
    g_delegation_chain.push_back(ctx.agent);

    // The answer has to fit whole in the caller's window (core/answer_size.h):
    // the specialist is told how much room there is, and its run enforces it.
    const AgentConfig caller = find_agent(ctx.agent);
    target.answer_limit = funes::delegated_answer_limit(
        caller.name.empty() ? AgentConfig{}.context_limit : caller.context_limit);
    const std::string briefed_task = task + funes::answer_size_brief(target.answer_limit);

    try {
        FunesAgent sub(target, reg, memory, defaults);
        // What the caller has read and whether it is a scheduled job carry
        // over (effects.h): reading an email in one agent and sending from
        // another is still a send after reading an email.
        sub.inherit(ctx);
        // No emit (black-box: sub-agent's own tool calls aren't streamed),
        // no images (this is a text task description, not the user's turn),
        // Persist::None (see file header).
        // The specialist runs as the delegating user: it shares the caller's
        // session, so its recall/remember and any result it stores have to
        // land in the same pool the caller will read them back from.
        std::string result = sub.run(briefed_task, ctx.session, ctx.user_id, ctx.permissions,
                                     nullptr, {}, Persist::None);
        const bool failed = funes::is_run_failure(result);
        std::cerr << "[delegate] " << ctx.agent << " → " << agent_name
                  << (failed ? " FAILED: " : " OK: ")
                  << result.substr(0, 200) << (result.size() > 200 ? "…" : "") << "\n";
        // A sub-agent that gave up returns a string like any other, so without
        // this the caller stores it, previews it, and relays it as content —
        // which is how a raw web_search dump once climbed two delegation hops
        // and was served to the user as a finished newsletter. Marking it as a
        // tool error also keeps it out of the result store, so it stays inline
        // and visible instead of turning into a preview envelope.
        return {result, failed};
    } catch (const std::exception& e) {
        std::cerr << "[delegate] " << ctx.agent << " → " << agent_name
                  << " EXCEPTION: " << e.what() << "\n";
        return {std::string("Delegation to '") + agent_name + "' failed: " + e.what(), true};
    }
}

} // namespace

int delegation_depth() { return g_delegation_depth; }

void register_delegation_tool(ToolRegistry& reg, MemoryStore& memory, const AgentDefaults& defaults,
                              std::function<AgentConfig(const std::string&)> find_agent,
                              std::function<std::vector<std::string>()> list_agent_names) {
    reg.add({
        "delegate_to_agent",
        "Hand a task to a specialist agent and get back its final answer. Use this instead of "
        "telling the user to switch agents themselves — you stay in the conversation and relay "
        "the result in your own voice. The specialist's own steps aren't shown to the user, so "
        "briefly mention what you had it do if it's not obvious from your answer. The answer "
        "comes back whole; the specialist is told to keep it short enough to relay.",
        {
            {"type", "object"},
            {"properties", {
                {"agent", {{"type", "string"},
                          {"description", "Name of the specialist agent, e.g. operator, researcher, tool-builder, agent-builder"}}},
                {"task",  {{"type", "string"},
                          {"description", "A clear, self-contained description of what the specialist should do"}}}
            }},
            {"required", json::array({"agent", "task"})}
        },
        [&reg, &memory, &defaults, find_agent, list_agent_names](const json& args, const ToolContext& ctx) {
            return delegate_handler(reg, memory, defaults, find_agent, list_agent_names, args, ctx);
        },
        // Bounded by answer_size.h, so never stored and previewed (see header).
        /*inline_result=*/true
    });
}
