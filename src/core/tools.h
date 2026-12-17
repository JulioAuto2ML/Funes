// =============================================================================
// src/core/tools.h — in-process tool registry
// =============================================================================
//
// Funes tools are plain C++ functions registered at startup — no HTTP hop, no
// protocol overhead. The registry converts tool definitions to OpenAI function
// schemas for the LLM, and dispatches calls made by the agent loop.
//
// External MCP servers are still supported (the agent merges their tools with
// this registry), but the built-in tools live here.
// =============================================================================

#pragma once
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>
#include "cgroup.h"
#include "json.hpp"
#include "llm_client.h"
#include "memory_provenance.h"
#include "permissions.h"

using json = nlohmann::json;

class MemoryStore;
struct AgentDefaults;
struct AgentConfig;

// Per-call context: which user, agent and chat session triggered the tool.
//
// Not a plain aggregate: the constructor defaults memory_scope to agent when
// left unset, so every existing 2-/3-arg `ToolContext{agent, session, ...}`
// call site (tests included) keeps today's behavior — its own isolated
// memory — without having to be updated. Only a caller that explicitly
// passes a 4th argument (FunesAgent::run, from AgentConfig::memory_scope)
// gets the sharing behavior.
struct ToolContext {
    std::string agent;
    std::string session;
    // Overrides the workspace directory read_file/write_file/execute_shell
    // were registered with, e.g. a skill-specific agent scoped to one
    // folder. Empty = use the server-wide default.
    std::string workspace_dir;
    // Which agent's memory pool recall/remember read and write — see
    // AgentConfig::memory_scope.
    std::string memory_scope;
    // Whose data this call reads and writes. Every memory, turn and stored
    // result the tool touches is scoped to it. Trailing (and defaulted to the
    // admin) rather than leading so the existing positional call sites in
    // tests keep compiling; the paths that matter — FunesAgent::run and
    // delegate_to_agent — all set it explicitly from the authenticated
    // request, and there is a test asserting delegation carries it across.
    // Unlike MemoryStore's methods, this default *does* compile a forgotten
    // user_id — into the admin's (review 7.32.1; CLAUDE.md says so now).
    int64_t user_id = 1;
    // What the caller is allowed to do. Checked at dispatch as well as when
    // the tool schema is built, because a model that can't see a tool will
    // sometimes still write the call out as prose, and llm_client rescues
    // those. Defaults to unrestricted so the many positional ToolContexts in
    // tests keep working; every path that serves a real request sets it.
    funes::Permissions permissions = funes::Permissions::unrestricted();
    // Which library scripts run_script may start for this agent
    // (AgentConfig::scripts). Empty means none — the opposite of an empty
    // tool allowlist, and deliberately so: a script installed tomorrow must
    // not become runnable by every agent that shipped today. Defaulted empty
    // rather than unrestricted for the same reason, so a call site that
    // doesn't know about scripts grants none instead of all.
    std::vector<std::string> scripts;
    // The message that started this run, verbatim — set once by
    // FunesAgent::run from its own user_message parameter, at the exact
    // point ctx is built, before the tool-calling loop starts. A tool that
    // knows its caller's task follows a fixed convention (e.g.
    // classify_decision's "State:/Question:/Options:") can parse what it
    // needs from here instead of requiring the model to re-type a
    // potentially large argument it already received as this same text.
    // Not a constructor parameter — added as a plain field so no existing
    // positional ToolContext(...) call site needs updating; left empty
    // there is simply nothing to fall back to.
    std::string task_text;
    // The third-party content this run has read so far (memory_provenance.h).
    // FunesAgent::run creates it and the tool loop adds to it after each call;
    // remember reads it to decide whether what it is about to store came from
    // the person or from a page. Shared so the const ToolContext& handlers
    // receive still sees the loop's updates. Null anywhere else — a context
    // that does not track provenance has seen nothing third-party.
    std::shared_ptr<funes::RunProvenance> provenance;
    // A scheduled job's run, or one delegated from it (effects.h): the gate
    // lets its host and external calls through, tainted or not, because
    // scheduling the job was the approval.
    bool scheduled = false;
    // 7.35: which job a scheduled run is, and what it may do once it has read
    // outside content (cron_jobs.allow, effects.h allow_covers). Set with
    // `scheduled` by cron_runner, inherited by delegates. A scheduled run with
    // no job (job_id 0, as in a test that only calls set_scheduled()) has no
    // list and is as exempt as before.
    int64_t                  job_id = 0;
    std::string              job_name;
    std::vector<std::string> job_allow;
    bool                     job_allow_set = false;
    // Set by the gate for a staged call (staging.h): run_script runs the script
    // with its writable directories overlaid, the changes landing here.
    std::string stage_dir;

    ToolContext(std::string agent_, std::string session_,
                std::string workspace_dir_ = "", std::string memory_scope_ = "",
                int64_t user_id_ = 1,
                funes::Permissions permissions_ = funes::Permissions::unrestricted(),
                std::vector<std::string> scripts_ = {})
        : agent(std::move(agent_)), session(std::move(session_)),
          workspace_dir(std::move(workspace_dir_)),
          memory_scope(memory_scope_.empty() ? agent : std::move(memory_scope_)),
          user_id(user_id_), permissions(std::move(permissions_)),
          scripts(std::move(scripts_)) {}
};

struct ToolResult {
    std::string text;
    bool        error = false;
    // Optional images alongside text (e.g. rendered pages of an image-only
    // PDF that has no extractable text layer) — carried into the tool-result
    // ChatMessage so a vision-capable backend can see them.
    std::vector<ImageAttachment> images;
    // What the program this call started cost, when it ran in a cgroup of its
    // own (cgroup.h) — appended to the call's `[tool]` line, never shown to
    // the model.
    std::optional<funes::cgroup::Usage> usage;
    // Set when the call did not run but was stored for the person to approve
    // (effects.h, proposals.h). Not an error — the run did what it could —
    // and the text says plainly that nothing happened yet.
    int64_t proposal_id = 0;
    // Set by a tool that succeeded without changing anything — publish_issue
    // on an issue already sent. Not an error for the model (its job is done),
    // but an approved proposal that did nothing must not be answered "Done"
    // (7.23: «aprobar 7» re-sent nothing and was answered "Listo").
    bool nothing_done = false;
};

using ToolHandler = std::function<ToolResult(const json& args, const ToolContext& ctx)>;

struct NativeTool {
    std::string name;
    std::string description;
    json        parameters;   // JSON-schema object for the arguments
    ToolHandler handler;
    // Exempt from the result store regardless of size (see result_store.h):
    // for a tool whose output is a structure the model has to see whole — a
    // numbered pool to pick from — rather than a document that happens to be
    // long. The tool then owns bounding its own output. Default false; a tool
    // that sets it is making a promise about size, not asking for a favour.
    bool        inline_result = false;
};

class ToolRegistry {
public:
    void add(NativeTool tool);
    bool has(const std::string& name) const { return tools_.count(name) > 0; }
    bool inline_result(const std::string& name) const {
        auto it = tools_.find(name);
        return it != tools_.end() && it->second.inline_result;
    }

    std::vector<std::string> names() const;

    // The handler a tool was registered with, null for an unknown name — for
    // code that needs to know what a tool is without running it (the fetch
    // gate asks a generated HTTP tool which URL it would request).
    const ToolHandler* handler(const std::string& name) const {
        auto it = tools_.find(name);
        return it == tools_.end() ? nullptr : &it->second.handler;
    }

    // OpenAI-format tool definitions, filtered by allowlist (empty = all).
    json openai_schema(const std::vector<std::string>& allowlist = {}) const;

    // Dispatch a call. Handler exceptions become error ToolResults — a tool
    // failure must never crash an agent run.
    ToolResult call(const std::string& name, const json& args,
                    const ToolContext& ctx) const;

private:
    std::map<std::string, NativeTool> tools_;
};

// ── built-in tool packs ───────────────────────────────────────────────────────
void register_web_tools(ToolRegistry& reg);                        // web_search, web_fetch
void register_memory_tools(ToolRegistry& reg, MemoryStore& store); // remember, recall
namespace funes::host { class EventStore; }
// host_changes, machine_recall (OS plan phase 4). store null when the machine
// memory is off, machine_uid() 0 while its account does not exist yet: the
// tools then say so.
void register_host_tools(ToolRegistry& reg, funes::host::EventStore* store,
                         MemoryStore& memory, std::function<int64_t()> machine_uid);
namespace funes::incidents { class IncidentStore; }
namespace funes { class ProposalStore; }
// incidents (self-healing H0), and fix_incident (7.23) when `proposals` is
// given: what heal.yaml (`heal_policy`) says to do about one incident, as a
// proposal or as words for a person. store null when the probes are off.
void register_incident_tools(ToolRegistry& reg, funes::incidents::IncidentStore* store,
                             funes::ProposalStore* proposals = nullptr,
                             const std::string& heal_policy = "");
void register_result_tools(ToolRegistry& reg, MemoryStore& store); // read_result
void register_context_tools(ToolRegistry& reg, MemoryStore& store,
                            const AgentDefaults& defaults);        // compress_context
void register_introspection_tools(ToolRegistry& reg);              // list_tools
void register_tool_builder(ToolRegistry& reg,
                           const std::string& generated_dir);       // create_tool
void register_agent_builder(ToolRegistry& reg, const std::string& agents_dir,
                            std::function<void()> reload_agents);  // create_agent
void register_file_tools(ToolRegistry& reg,
                         const std::string& workspace_dir);        // read_file, write_file, list_files
void register_shell_tool(ToolRegistry& reg,
                         const std::string& workspace_dir);        // execute_shell
void register_script_tools(ToolRegistry& reg, const std::string& workspace_dir,
                           const std::string& scripts_dir);        // list_scripts, run_script
// practice_exercises, practice_history, practice_plan (tools/practice_tools.cpp)
void register_practice_tools(ToolRegistry& reg, const std::string& workspace_dir,
                             const std::string& practice_dir,
                             std::function<std::string(int64_t)> locale_for);
void register_delegation_tool(ToolRegistry& reg, MemoryStore& memory, const AgentDefaults& defaults,
                              std::function<AgentConfig(const std::string&)> find_agent,
                              std::function<std::vector<std::string>()> list_agent_names);
                                                                     // delegate_to_agent
// How many delegate_to_agent hops deep the current thread is: 0 for the agent
// a person (or cron) is talking to, 1 inside its specialist. For logging.
int delegation_depth();
void register_classify_decision_tool(ToolRegistry& reg,
                                     const AgentDefaults& defaults);  // classify_decision
