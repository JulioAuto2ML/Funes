// =============================================================================
// src/core/agent.h — FunesAgent: one agent turn with memory and tools
// =============================================================================
//
// Slimmed port of the AresOS AgentInstance. What remains:
//   - the multi-step LLM ↔ tool loop with exact-signature loop detection
//   - YAML agent config (prompt, tool allowlist, LLM settings)
//   - external MCP server support (tools merged with the native registry)
// What was cut: capability tokens, governance hooks, audit log, pause/resume,
// sub-agent spawning.
//
// What was added:
//   - automatic memory: relevant memories are recalled and injected into the
//     system prompt before the run; the exchange is stored afterwards
//   - conversation history per session (loaded from / saved to MemoryStore)
//   - an event callback so the HTTP layer can stream progress live:
//       "memories"    {items: [{id, text, score, created_at}]}
//       "delta"       {text}                       — streamed answer fragment
//       "tool_call"   {name, args}
//       "tool_result" {name, preview, error}
//       "context_compressed" {turns_folded, summary_preview}
//       "usage"       {used, limit, estimated}     — one per run(), context gauge
// =============================================================================

#pragma once
#include "agent_config.h"
#include "agent_roster.h"
#include "context_compressor.h"
#include "llm_client.h"
#include "memory.h"
#include "tools.h"
#include "mcp_client.h"
#include "mcp_pool.h"
#include "proposals.h"
#include "fetch_gate.h"
#include <atomic>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

using EventFn = std::function<void(const std::string& type, const json& data)>;

struct AgentDefaults {
    std::string llm_url      = "http://localhost:8080";
    std::string llm_api_key;
    std::string llm_provider = "openai";
    std::string llm_model;              // used when agent model is "default"
    std::string vision_url;             // if set, image-bearing turns use this endpoint
    int         memory_turns = 10;      // past turns loaded per run
    int         memory_recall_k = 4;    // memories injected per run
    // Recalled memories below this cosine similarity are not injected
    // (FUNES_MEMORY_MIN_SCORE, 7.26). 0 = inject the top k whatever they
    // score, the pre-7.26 behaviour. Depends on the embedding model.
    double      memory_min_score = 0.0;
    // What a person's exchange leaves in long-term memory (FUNES_AUTO_MEMORY).
    // Extract (7.2): queued, and a background pass stores the facts it
    // established (fact_extraction.h). Off: nothing; the transcript is in
    // turns either way. (Log, the pre-7.2 `User said … I replied …` memory,
    // was removed in 7.27.)
    enum class AutoMemory { Off, Extract };
    AutoMemory  auto_memory  = AutoMemory::Extract;

    // The caller's view of the other loaded agents, excluding itself: the ones
    // it may delegate to, and the ones it may not with the reason why. Wired
    // up in main.cpp once FunesApi owns the agent table, so an agent with the
    // delegate_to_agent tool learns its roster from agents/*.yaml at request
    // time instead of from a hardcoded prompt list.
    //
    // Takes the caller's permissions because an unfiltered roster is worse
    // than no roster: the model reads about an agent it cannot use, delegates
    // to it, is refused, and then has to explain a failure whose cause is not
    // in its context — so it invents one. See core/agent_roster.h.
    //
    // Left unset in contexts without an agent table (e.g. tests).
    std::function<funes::Roster(const std::string&, const funes::Permissions&)> agent_roster;

    // 5.0: the locale of the account a run is acting for ("es", "pt-BR"), or
    // "" when it cannot be resolved. Wired in main.cpp from UserStore, the
    // same way agent_roster is wired from the agent table — the alternative
    // was a UserStore reference inside FunesAgent, which would put
    // authentication state in the loop that runs the model.
    //
    // A resolver rather than a field because the locale belongs to whoever
    // the run is *for*, not to the server or the agent: delegated sub-agents
    // and cron jobs carry the caller's user_id, so they get the right
    // language without any of them having to pass it along.
    std::function<std::string(int64_t)> user_locale;

    // Where the central script library lives (FUNES_SCRIPTS_DIR, default
    // ./scriptlib). The loop reads it to tell an agent, in its system prompt,
    // which scripts it may run and what arguments they take — the same
    // treatment the agent roster gets, and for the same reason: a capability
    // the model has to discover with a tool call is one a small model will
    // instead guess at, usually by reaching for execute_shell. Empty in
    // contexts with no library (tests); run_script then has nothing to load
    // and says so.
    std::string scripts_dir;

    // Where the effects gate stores what a tainted run wanted to do
    // (effects.h, proposals.h). Null in contexts without one (most tests):
    // a call the gate stops is then refused outright rather than run.
    funes::ProposalStore* proposals = nullptr;

    // Where the fetch gate counts (fetch_gate.h, 7.34). Null in contexts
    // without one (most tests): the journal line is still written.
    funes::fetch_gate::Stats* fetch_stats = nullptr;
};

// What a run leaves behind in the database. See FunesAgent::run.
enum class Persist {
    None,       // nothing — a delegated sub-agent call
    TurnsOnly,  // session history, but no auto-memory — `funes ask` with piped input
    Full        // history and auto-memory — a person talking
};

class FunesAgent {
public:
    // tools and memory must outlive the agent. One FunesAgent per request.
    FunesAgent(const AgentConfig& cfg, ToolRegistry& tools, MemoryStore& memory,
               const AgentDefaults& defaults);
    ~FunesAgent();

    // Run one conversational turn. `images` (if any) attach to this turn's
    // user message only — they are not persisted into session history, so
    // they don't replay (or bloat storage) on future turns. Whether the
    // model actually sees them depends on the backend supporting vision.
    //
    // `persist` decides what this run leaves behind. It is three-valued
    // rather than a bool because the two things it used to gate together are
    // wanted separately:
    //
    //   Full      — a real conversation. Session history, the rolling summary
    //               and the auto-memory write.
    //   TurnsOnly — a transcript worth keeping whose text the person did not
    //               write: `journalctl … | funes ask` (local_socket.cpp). An
    //               auto-memory would say `User said: "<the log>"`.
    //   None      — delegated sub-agent calls (src/core/tools/delegation.cpp):
    //               the task/answer isn't a turn in the visible conversation,
    //               and the orchestrating call persists its own. And, since
    //               7.29, scheduled runs (cron_runner.cpp): nobody read their
    //               transcripts, which were most of the conversation table.
    //
    // The specialist's own recall/remember tool calls are unaffected by all
    // three — an agent that deliberately stores something still does.
    //
    // `perms` is what that user may do: it narrows the tool schema this run
    // offers the model, and is re-checked at dispatch. It only ever
    // restricts — the result is intersected with the agent's own tool list,
    // so granting a user a tool cannot give it to them through an agent that
    // was never given it.
    //
    // `user_id` is whose memories, history and stored results this run reads
    // and writes. Required rather than defaulted: every caller genuinely
    // knows who it is acting for — the API from the authenticated request,
    // the cron runner from the job's owner, delegation from its caller — and
    // a default would let a new call site silently write into the admin's
    // pool instead of failing to compile.
    //
    // Returns the final assistant text. Throws std::runtime_error on
    // unrecoverable LLM errors.
    std::string run(const std::string& user_message, const std::string& session,
                    int64_t user_id,
                    const funes::Permissions& perms,
                    const EventFn& emit = nullptr,
                    const std::vector<ImageAttachment>& images = {},
                    Persist persist = Persist::Full);

    const AgentConfig& config() const { return cfg_; }

    // Where this run's authority comes from, for the effects gate
    // (effects.h). Call before run().
    //   set_scheduled  — a cron job: scheduling it was the approval.
    //   inherit        — a delegated run: the caller's taint and schedule
    //                    carry over, so reading an email in one agent and
    //                    sending in another is still a tainted send.
    //                    With a job (7.35) the run also knows which job it is and
    //                    what that job may do after reading outside content.
    void set_scheduled() { scheduled_ = true; }
    void set_scheduled(int64_t job_id, const std::string& job_name,
                       const std::vector<std::string>& allow) {
        scheduled_ = true; job_id_ = job_id; job_name_ = job_name;
        job_allow_ = allow; job_allow_set_ = true;
    }
    void inherit(const ToolContext& caller);

    // Run a proposal the person approved, as this agent, for `perms` as they
    // are now. Refused if the agent no longer offers the tool or the person
    // may no longer call it. Not gated: the approval is the point.
    ToolResult execute_proposal(const funes::Proposal& p, const funes::Permissions& perms);

private:
    AgentConfig   cfg_;
    ToolRegistry& tools_;
    MemoryStore&  memory_;
    AgentDefaults defaults_;
    LLMClient     llm_;
    std::unique_ptr<LLMClient> vision_llm_;  // set when FUNES_VISION_URL is configured
    json          tools_schema_;   // native + MCP, filtered by allowlist

    // External MCP servers (usually none), SSE or stdio. tool name → client index.
    // A stdio server is leased from McpPool (mcp_pool.h) and goes back to it
    // when this agent — one request — is destroyed; SSE/HTTP ones are owned.
    struct McpConn {
        std::unique_ptr<mcp::client> owned;
        funes::McpLease              lease;
        mcp::client* get() const { return lease ? lease.client() : owned.get(); }
    };
    std::vector<McpConn>                          mcp_clients_;
    std::unordered_map<std::string, std::size_t>  mcp_tool_index_;
    // Per MCP tool: its effect class and whether its result is own data.
    std::unordered_map<std::string, funes::Effect> mcp_tool_effect_;
    std::set<std::string>                          mcp_own_data_;

    bool                  scheduled_ = false;
    int64_t                  job_id_ = 0;          // 7.35, see ToolContext::job_id
    std::string              job_name_;
    std::vector<std::string> job_allow_;
    bool                     job_allow_set_ = false;
    std::set<std::string> inherited_sources_;
    std::set<std::string> inherited_earlier_;
    // 7.33: the destinations the caller's run had seen (identifiers.h), and
    // whether this run is a delegate — whose message is the model's task text,
    // not something the person wrote.
    funes::IdentifierProvenance inherited_ids_;
    funes::urls::UrlProvenance  inherited_urls_;   // 7.34: the URLs it had seen
    bool                        delegated_ = false;

    // The effect class of one call (effects.h): built-in, script, MCP tool.
    // What the tool itself would refuse (script not granted, shell off), so
    // the effects gate does not propose a call that can only fail. "" = none.
    std::string refusal_before_gate(const std::string& name, const nlohmann::json& args,
                                    const ToolContext& ctx) const;
    funes::Effect effect_of(const std::string& name, const json& args) const;
    // Store the call as a proposal and say so, instead of running it.
    // The identifier gate (7.33): the call aims at a destination only a
    // tainted memory named. Stored as a proposal carrying `triggers`.
    // The fetch gate (fetch_gate.h, 7.34): classify the URL of a web_fetch or
    // generated HTTP tool call against what this run has seen, count and log
    // it, and in `propose` mode hold a composed web_fetch. nullopt = go on.
    std::optional<ToolResult> fetch_gate(const std::string& name, const nlohmann::json& args,
                                         const ToolContext& ctx);
    ToolResult propose_identifiers(const std::string& name, const nlohmann::json& args,
                                   const ToolContext& ctx, funes::Effect effect,
                                   const std::vector<funes::IdentifierProvenance::Hit>& hits);
    ToolResult propose(const std::string& name, const json& args, const ToolContext& ctx,
                       funes::Effect effect);
    // A host script's call: run it against a copy, store what it changed as a
    // proposal (staging.h). Falls back to propose() when it cannot be staged.
    ToolResult stage(const std::string& name, const json& args, const ToolContext& ctx);

    void connect_mcp_servers();
    void register_mcp_tools(const std::vector<mcp::tool>& server_tools, McpConn conn,
                            const McpServerConfig& srv);
    static json mcp_tool_to_openai(const mcp::tool& t);

    // In this run's schema: the agent's allowlist, narrowed by permissions.
    bool offers(const std::string& name) const;
    // Dispatch one tool call: refused unless offers(name), then native
    // registry first, then MCP servers.
    ToolResult dispatch_tool(const std::string& name, const json& args,
                             const ToolContext& ctx);

    std::string run_loop(std::vector<ChatMessage>& history, const ToolContext& ctx,
                         const EventFn& emit, int& prompt_tokens_out,
                         bool use_vision_first = false);
};

namespace funes {
std::atomic<bool>*& cancel_flag();
}
