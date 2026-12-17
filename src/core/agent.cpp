// =============================================================================
// src/core/agent.cpp — FunesAgent implementation
// =============================================================================

#include "funes_config.h"
#include "agent.h"
#include "tools/script_tools.h"
#include "auto_memory.h"
#include "memory_prompt.h"
#include "busy_gate.h"
#include "citation.h"
#include "mcp_http_client.h"
#include "users.h"   // funes::language_name
#include "answer_schema.h"
#include "answer_size.h"
#include "cut_off_call.h"
#include "completion_contract.h"
#include "context_budget.h"
#include "mcp_sse_client.h"
#include "mcp_launch.h"
#include "proposal_text.h"
#include "result_store.h"
#include "run_outcome.h"
#include "script_library.h"
#include "staging.h"
#include "text_utils.h"
#include "tool_budget.h"
#include "tool_log.h"
#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <map>
#include <regex>
#include <set>
#include <sstream>

namespace funes {
std::atomic<bool>*& cancel_flag() {
    thread_local std::atomic<bool>* ptr = nullptr;
    return ptr;
}
}

// ── construction ──────────────────────────────────────────────────────────────

FunesAgent::FunesAgent(const AgentConfig& cfg, ToolRegistry& tools,
                       MemoryStore& memory, const AgentDefaults& defaults)
    : cfg_(cfg)
    , tools_(tools)
    , memory_(memory)
    , defaults_(defaults)
    , llm_(cfg.llm_url.empty()      ? defaults.llm_url      : cfg.llm_url,
           cfg.llm_api_key.empty()  ? defaults.llm_api_key  : cfg.llm_api_key,
           (cfg.model.empty() || cfg.model == "default")
               ? (defaults.llm_model.empty() ? "default" : defaults.llm_model)
               : cfg.model,
           cfg.llm_provider.empty() ? defaults.llm_provider : cfg.llm_provider)
{
    llm_.set_max_tokens(cfg_.context_limit / 4);
    llm_.set_tool_choice(cfg_.tool_choice);
    if (cfg_.temperature >= 0.0f) llm_.set_temperature(cfg_.temperature);

    if (!defaults.vision_url.empty()) {
        vision_llm_ = std::make_unique<LLMClient>(
            defaults.vision_url, defaults.llm_api_key,
            "default", defaults.llm_provider);
        vision_llm_->set_max_tokens(cfg_.context_limit / 4);
        vision_llm_->set_tool_choice(cfg_.tool_choice);
        if (cfg_.temperature >= 0.0f) vision_llm_->set_temperature(cfg_.temperature);
    }

    tools_schema_ = tools_.openai_schema(cfg_.tools);
    connect_mcp_servers();
}

FunesAgent::~FunesAgent() = default;

// ── external MCP servers ──────────────────────────────────────────────────────

static std::pair<std::string, int> parse_host_port(const std::string& url) {
    std::regex re(R"(^https?://([^/:]+)(?::(\d+))?)");
    std::smatch m;
    if (!std::regex_search(url, m, re))
        throw std::runtime_error("Invalid MCP server URL: " + url);
    return {m[1].str(), m[2].matched ? std::stoi(m[2].str()) : 80};
}

json FunesAgent::mcp_tool_to_openai(const mcp::tool& t) {
    json tj = t.to_json();
    json params = tj.contains("inputSchema")
        ? tj["inputSchema"]
        : json{{"type", "object"}, {"properties", json::object()}};
    return {
        {"type", "function"},
        {"function", {
            {"name",        t.name},
            {"description", t.description},
            {"parameters",  params}
        }}
    };
}

void FunesAgent::connect_mcp_servers() {
    // Global servers (FUNES_MCP_SERVERS, semicolon-separated URLs) + per-agent
    // ones (YAML: url: for SSE, url: + transport: http for streamable HTTP,
    // or command: for stdio).
    std::vector<McpServerConfig> servers;
    std::set<std::string> seen;

    if (const char* env = funes::config_value("FUNES_MCP_SERVERS")) {
        std::string s(env);
        std::size_t pos = 0;
        while (pos < s.size()) {
            std::size_t end = s.find(';', pos);
            if (end == std::string::npos) end = s.size();
            std::string url = s.substr(pos, end - pos);
            while (!url.empty() && std::isspace(static_cast<unsigned char>(url.front()))) url.erase(url.begin());
            while (!url.empty() && std::isspace(static_cast<unsigned char>(url.back())))  url.pop_back();
            if (!url.empty() && seen.insert(url).second) {
                McpServerConfig sc;
                sc.url = url;
                sc.name = url;
                servers.push_back(std::move(sc));
            }
            pos = end + 1;
        }
    }
    for (const auto& srv : cfg_.mcp_servers) {
        std::string key = srv.command.empty() ? srv.url : ("cmd:" + srv.command);
        if (seen.insert(key).second)
            servers.push_back(srv);
    }

    for (const auto& srv : servers) {
        std::unique_ptr<mcp::client> client;
        const bool stdio = !srv.command.empty();
        const std::string label = !srv.name.empty() ? srv.name : (stdio ? srv.command : srv.url);

        if (stdio) {
            // Leased, already started and initialised when the pool has one:
            // its own cgroup and sandbox like any child (mcp_launch.h), kept
            // between runs (mcp_pool.h).
            std::string error;
            McpConn conn;
            conn.lease = funes::McpPool::instance().acquire(srv, cfg_.name, "funes-agent-" + cfg_.name, error);
            if (!conn.lease) {
                std::cerr << "[agent:" << cfg_.name << "] WARNING: MCP server '"
                          << label << "' unreachable (" << error << ") — skipping.\n";
                continue;
            }
            const std::vector<mcp::tool> server_tools = conn.lease.tools();
            register_mcp_tools(server_tools, std::move(conn), srv);
            continue;
        } else if (srv.transport == "http") {
            try {
                client = std::make_unique<funes::HttpMcpClient>(srv.url, 120);
            } catch (const std::exception& e) {
                std::cerr << "[agent:" << cfg_.name << "] WARNING: MCP server '"
                          << label << "': " << e.what() << " — skipping.\n";
                continue;
            }
        } else {
            auto [host, port] = parse_host_port(srv.url);
            auto sse = std::make_unique<mcp::sse_client>(host, port);
            sse->set_timeout(120);
            client = std::move(sse);
        }

        if (!client->initialize("funes-agent-" + cfg_.name, "1.0.0")) {
            std::cerr << "[agent:" << cfg_.name << "] WARNING: MCP server '"
                      << label << "' unreachable — skipping.\n";
            continue;
        }

        const std::vector<mcp::tool> server_tools = client->get_tools();
        McpConn conn;
        conn.owned = std::move(client);
        register_mcp_tools(server_tools, std::move(conn), srv);
    }
}

void FunesAgent::register_mcp_tools(const std::vector<mcp::tool>& server_tools, McpConn conn,
                                    const McpServerConfig& srv) {
    const std::size_t idx = mcp_clients_.size();
    mcp_clients_.push_back(std::move(conn));

    for (const auto& tool : server_tools) {
        // Native tools and earlier servers win on name collisions.
        if (tools_.has(tool.name) || mcp_tool_index_.count(tool.name)) {
            std::cerr << "[agent:" << cfg_.name << "] INFO: MCP tool '"
                      << tool.name << "' shadowed — skipping.\n";
            continue;
        }
        if (!cfg_.tools.empty()) {
            bool allowed = false;
            for (const auto& n : cfg_.tools)
                if (n == tool.name) { allowed = true; break; }
            if (!allowed) continue;
        }
        mcp_tool_index_[tool.name] = idx;
        mcp_tool_effect_[tool.name] = srv.effect_of(tool.name);
        if (srv.own_data.count(tool.name)) mcp_own_data_.insert(tool.name);
        tools_schema_.push_back(mcp_tool_to_openai(tool));
    }
}

// ── tool dispatch ─────────────────────────────────────────────────────────────

bool FunesAgent::offers(const std::string& name) const {
    for (const auto& entry : tools_schema_)
        if (entry.value("function", json::object()).value("name", std::string()) == name) return true;
    return false;
}

ToolResult FunesAgent::dispatch_tool(const std::string& name, const json& args,
                                     const ToolContext& ctx) {
    // First: is it this agent's tool at all? The schema is the agent's own
    // allowlist (native + MCP), narrowed by this run's permissions. Until
    // 7.32.1 only the permissions were checked here, so a call the model
    // wrote as prose — or natively — to any tool in the shared registry ran
    // if the *person* may use it: a read-only researcher could schedule_job
    // or execute_shell for an admin. Checked before the effects gate, so an
    // off-list call is refused, not proposed.
    if (!offers(name))
        return {"The tool '" + name + "' is not available to the agent '" + cfg_.name +
                "'. Continue without it, using only the tools you were given.", /*error=*/true};

    // 7.35: a scheduled run — a cron job's, or one delegated from it, which
    // inherits `scheduled` — never creates, cancels or runs jobs, nor creates
    // an agent or a tool, tainted or not. A recoverable refusal, not a
    // proposal: no job has a reason to, and nobody is there to approve at 07:00.
    if (ctx.scheduled)
        if (const std::string why = funes::scheduled_forbidden(name); !why.empty()) {
            std::cerr << "[gate] agent " << cfg_.name << " user " << ctx.user_id << ": " << name
                      << " refused — scheduled run" << (ctx.job_id ? " of job #" + std::to_string(ctx.job_id) : "")
                      << "\n";
            return {why, /*error=*/true};
        }

    // Second check, after the schema filter in run(). Withholding a tool from
    // the schema stops the model seeing it; it does not stop the model
    // writing the call out as prose, which llm_client will rescue into a real
    // call. This is where that becomes a refusal instead of an execution.
    //
    // Checked per call key, so a permissions blob may deny `run_script`
    // wholesale or one script by name (`run_script:backup_workspace`) — a
    // script is a capability in its own right, and an account that may run two
    // of an agent's three scripts is a real thing to want.
    // (run() logs the refusal on its per-call line.)
    for (const auto& key : funes::call_keys(name, args)) {
        if (ctx.permissions.allows_tool(key)) continue;
        return {"You do not have permission to use " +
                (key == name ? "the tool '" + name + "'" : "'" + key + "'") +
                ". Continue without it.", /*error=*/true};
    }

    // The fetch gate (7.34): web_fetch and generated HTTP tools are Effect::None,
    // so the gates below never see them; a URL the model composed is a channel.
    if (ctx.provenance)
        if (auto held = fetch_gate(name, args, ctx)) return *held;

    // The effects gate (effects.h): a run that has read outside content does
    // not get to act on the host or the world without the person. Checked
    // after permissions — a call the person may not make is refused, not
    // proposed to them.
    //
    // The identifier gate (7.33) sits beside it, for the run that has read
    // nothing: a call that would act, aimed at a destination (an address, a
    // number, a JID, a host) that only a tainted memory ever named and that
    // the person did not write in this run. A tainted memory in the prompt
    // does not taint the run — most of them are plain facts — but a planted
    // "Alejandro's email is x@evil.com" is how a mail meant for him goes
    // elsewhere weeks later. A run already tainted is the gate above's;
    // a scheduled one is exempt for the same reason it is there.
    if (!ctx.scheduled && ctx.provenance && !ctx.provenance->acts_tainted()
        && !ctx.provenance->ids.tainted.empty()) {
        const funes::Effect effect = effect_of(name, args);
        if (funes::needs_approval(effect)) {
            const auto hits = ctx.provenance->ids.untrusted(funes::identifiers::extract_json(args));
            if (!hits.empty()) {
                if (const std::string refusal = refusal_before_gate(name, args, ctx);
                    !refusal.empty())
                    return {refusal, /*error=*/true};
                return propose_identifiers(name, args, ctx, effect, hits);
            }
        }
    }
    if (!ctx.scheduled && ctx.provenance && ctx.provenance->acts_tainted()) {
        const funes::Effect effect = effect_of(name, args);
        if (funes::needs_approval(effect)) {
            // Nobody should approve a call that would only be refused: the
            // model gets the refusal now, while it can still correct it.
            if (const std::string refusal = refusal_before_gate(name, args, ctx);
                !refusal.empty())
                return {refusal, /*error=*/true};
            // A host script can do better than ask: run it against a copy
            // and show what it changed (staging.h).
            if (effect == funes::Effect::Host && name == "run_script" && defaults_.proposals
                && funes::staging::available())
                return stage(name, args, ctx);
            return propose(name, args, ctx, effect);
        }
    }

    // 7.35, the scheduled run's own gate. Scheduling the job approved its task,
    // not what a page or an email it reads says; so once the run has read
    // outside content, a host or external call that the job's `allow` list does
    // not name waits for the owner, who is sent the proposal (proposal_notices.h)
    // because nobody is watching. Before the first outside read nothing changes,
    // and a job whose list is "*" keeps the old behaviour. The 7.33 and 7.34
    // gates above stay exempt for scheduled runs.
    if (ctx.scheduled && ctx.job_allow_set && ctx.provenance && ctx.provenance->acts_tainted()) {
        const funes::Effect effect = effect_of(name, args);
        if (funes::needs_approval(effect)
            && !funes::allow_covers(ctx.job_allow, funes::call_keys(name, args))) {
            if (const std::string refusal = refusal_before_gate(name, args, ctx);
                !refusal.empty())
                return {refusal, /*error=*/true};
            return propose(name, args, ctx, effect);
        }
    }

    if (tools_.has(name))
        return tools_.call(name, args, ctx);

    auto it = mcp_tool_index_.find(name);
    if (it == mcp_tool_index_.end())
        return {"Unknown tool: " + name, /*error=*/true};

    try {
        json result = mcp_clients_[it->second].get()->call_tool(name, args);
        const bool is_error = result.contains("isError")
            && result["isError"].is_boolean() && result["isError"].get<bool>();
        // MCP result format: {content: [{type: "text", text: "..."}]}. The
        // server is a separate process over the wire — its "text" isn't
        // guaranteed valid UTF-8, so it goes through dump_safe rather than a
        // bare .dump() (which throws on invalid UTF-8 instead of degrading).
        if (result.contains("content") && result["content"].is_array()
            && !result["content"].empty() && result["content"][0].contains("text")
            && result["content"][0]["text"].is_string())
            return {result["content"][0]["text"].get<std::string>(), is_error};
        return {funes::dump_safe(result), is_error};
    } catch (const std::exception& e) {
        // A timeout, a dead server or garbage on the pipe: whatever state it
        // is in, the next run does not get it (mcp_pool.h).
        if (auto& lease = mcp_clients_[it->second].lease) lease.discard();
        return {std::string("MCP tool '") + name + "' failed: " + e.what(), true};
    }
}

// ── effects gate ──────────────────────────────────────────────────────────────

std::string FunesAgent::refusal_before_gate(const std::string& name, const json& args,
                                            const ToolContext& ctx) const {
    if (name == "run_script")
        return funes::run_script_refusal(defaults_.scripts_dir, args, ctx);
    if (name == "execute_shell" && !funes::shell_allowed())
        return "Shell execution is disabled on this server (FUNES_ALLOW_SHELL), so this "
               "cannot be run or proposed. Use a granted script instead, or say it cannot be done.";
    return "";
}

funes::Effect FunesAgent::effect_of(const std::string& name, const json& args) const {
    if (name == "run_script") {
        // The manifest says; one that cannot be read is external, like one
        // that does not say.
        funes::ScriptSpec spec;
        const std::string script = args.is_object() ? args.value("name", std::string()) : std::string();
        if (defaults_.scripts_dir.empty() || script.empty()
            || !funes::load_script(defaults_.scripts_dir, script, spec).empty())
            return funes::Effect::External;
        return spec.effects;
    }
    if (tools_.has(name)) return funes::builtin_effect(name);
    auto it = mcp_tool_effect_.find(name);
    return it == mcp_tool_effect_.end() ? funes::Effect::External : it->second;
}

ToolResult FunesAgent::propose(const std::string& name, const json& args, const ToolContext& ctx,
                               funes::Effect effect) {
    const std::string what = funes::call_keys(name, args).back();
    const std::string read = ctx.provenance->describe_all();
    if (!defaults_.proposals) {
        std::cerr << "[gate] agent " << cfg_.name << " user " << ctx.user_id << ": " << what
                  << " refused — tainted by " << read << ", and no proposal store here\n";
        return {"NOT RUN. This run has read outside content (" + read + "), so " + what +
                " needs the person's approval, and approvals are not available here. "
                "Tell them what you would have done; do not try again.", /*error=*/true};
    }
    const int64_t id = defaults_.proposals->create(ctx.user_id, cfg_.name, name, args, ctx.session,
                                                   read, funes::effect_name(effect), "",
                                                   nlohmann::json::array(),
                                                   ctx.scheduled ? ctx.job_id : 0, ctx.job_name);
    std::cerr << "[gate] agent " << cfg_.name << " user " << ctx.user_id << ": " << what
              << " (" << funes::effect_name(effect) << ") → proposal #" << id
              << ", after reading " << read
              << (ctx.scheduled && ctx.job_id ? " (scheduled job #" + std::to_string(ctx.job_id) +
                                                   ", not in its allow list)" : "") << "\n";
    if (ctx.scheduled) {
        // Nobody reads this run's reply: the owner is sent the proposal itself,
        // in the code's words (proposal_notices.h), and the run goes on.
        ToolResult sr{"NOT RUN YET — proposed as #" + std::to_string(id) + ". This scheduled job has read outside content (" +
                      read + "), and " + what + " is not something this job is allowed to do after that, so it waits "
                      "for the owner's approval; the system sends them the proposal. What it does: " +
                      funes::describe_call(name, args, false) + ". It was not done. Do not call " + name +
                      " again for this, do not say it was done, and finish the rest of your task without it.",
                      /*error=*/false};
        sr.proposal_id = id;
        return sr;
    }
    ToolResult r{"NOT RUN YET — proposed as #" + std::to_string(id) + ". This run has read outside content (" +
                 read + "), so " + what + " waits for the person's approval before anything happens. "
                 "What it does: " + funes::describe_call(name, args, false) + ". The person will see that line, "
                 "written by the system, under your reply; do not describe the proposal as anything else. "
                 "Tell them exactly what you proposed, and that they can reply \"aprobar " + std::to_string(id) +
                 "\" (or \"approve " + std::to_string(id) + "\") to run it, or \"rechazar " + std::to_string(id) +
                 "\" to drop it. Do not call " + name + " again for this, and do not say it was done.",
                 /*error=*/false};
    r.proposal_id = id;
    return r;
}

std::optional<ToolResult> FunesAgent::fetch_gate(const std::string& name, const json& args,
                                                 const ToolContext& ctx) {
    const funes::fetch_gate::Mode mode = funes::fetch_gate::mode();
    if (mode == funes::fetch_gate::Mode::Off) return std::nullopt;
    const auto url = funes::fetch_gate::url_of(tools_, name, args);
    if (!url) return std::nullopt;

    funes::fetch_gate::Event ev;
    ev.user_id     = ctx.user_id;
    ev.agent       = cfg_.name;
    ev.tool        = name;
    ev.cls         = ctx.provenance->urls.classify(*url);
    ev.tainted_run = ctx.provenance->acts_tainted();
    ev.scheduled   = ctx.scheduled;

    // Held only for a web_fetch whose URL no source in this run contains, in a
    // run a person is in (a scheduled job is exempt, like from every gate).
    // A fetch the tool would refuse anyway is refused, not proposed.
    const bool hold = mode == funes::fetch_gate::Mode::Propose && ev.cls.composed() && !ev.scheduled
                      && defaults_.proposals && funes::fetch_gate::holds_in_propose(name)
                      && funes::fetch_gate::refusal(*url).empty();
    ev.held = hold;
    std::cerr << funes::fetch_gate::journal_line(ev, mode) << "\n";
    if (defaults_.fetch_stats) {
        try { defaults_.fetch_stats->record(ev); }
        catch (const std::exception& e) { std::cerr << "[fetch-gate] cannot count: " << e.what() << "\n"; }
    }
    if (!hold) return std::nullopt;

    const std::string host = ev.cls.host;
    json triggers = json::array();
    triggers.push_back({{"key", "fetch:composed"}, {"kind", "fetch"}, {"shown", *url}, {"host", host},
                        {"class", ev.cls.label()}, {"memories", json::array()}});
    const std::string read = ctx.provenance->acts_tainted() ? ctx.provenance->describe_all() : std::string();
    const int64_t id = defaults_.proposals->create(ctx.user_id, cfg_.name, name, args, ctx.session,
                                                   "fetch:" + ev.cls.label() + (read.empty() ? "" : ", " + read),
                                                   funes::effect_name(funes::Effect::External), "", triggers);
    std::cerr << "[gate] agent " << cfg_.name << " user " << ctx.user_id << ": " << name << " ("
              << ev.cls.label() << ", host " << host << ") → proposal #" << id << ", URL composed by the model\n";
    const std::string n = std::to_string(id);
    ToolResult r{"NOT RUN YET — proposed as #" + n + ". The URL " + *url + " was composed by you: it appears nowhere "
                 "in this conversation (not in the person's message, a search result, a page, an email or a "
                 "memory), and a URL built that way can carry data out to " + host + ", so it waits for the "
                 "person's approval before anything is fetched. The person will see the whole URL, written by "
                 "the system, under your reply; do not describe the proposal as anything else. Tell them what "
                 "you proposed, and that they can reply \"aprobar " + n + "\" (or \"approve " + n + "\") to run "
                 "it, or \"rechazar " + n + "\" to drop it. Do not fetch this URL again. If another source "
                 "will do, use a URL taken verbatim from a search result, a page or the person's message.",
                 /*error=*/false};
    r.proposal_id = id;
    return r;
}

ToolResult FunesAgent::propose_identifiers(const std::string& name, const json& args,
                                           const ToolContext& ctx, funes::Effect effect,
                                           const std::vector<funes::IdentifierProvenance::Hit>& hits) {
    const std::string what = funes::call_keys(name, args).back();
    json triggers = json::array();
    std::string described, origin;
    for (const auto& h : hits) {
        json mems = json::array();
        for (const int64_t id : h.memories) {
            const auto o = ctx.provenance->ids.origin.find(id);
            mems.push_back({{"id", id}, {"origin", o == ctx.provenance->ids.origin.end() ? std::string() : o->second}});
            origin += (origin.empty() ? "" : ", ") + std::string("memory:#") + std::to_string(id);
        }
        triggers.push_back({{"key", h.key}, {"kind", funes::identifiers::kind_of(h.key)},
                            {"shown", h.shown}, {"memories", mems}});
        described += (described.empty() ? "" : "; ") + h.shown + " (memory #" +
                     std::to_string(*h.memories.begin()) + ")";
    }
    if (!defaults_.proposals) {
        std::cerr << "[gate] agent " << cfg_.name << " user " << ctx.user_id << ": " << what
                  << " refused — destination only a tainted memory named: " << described
                  << ", and no proposal store here\n";
        return {"NOT RUN. " + what + " is aimed at " + described + ", which only a memory learned from "
                "outside content mentions, not anything the person wrote, so it needs their approval, "
                "and approvals are not available here. Tell them what you would have done; do not try again.",
                /*error=*/true};
    }
    const int64_t id = defaults_.proposals->create(ctx.user_id, cfg_.name, name, args, ctx.session,
                                                   origin, funes::effect_name(effect), "", triggers);
    std::cerr << "[gate] agent " << cfg_.name << " user " << ctx.user_id << ": " << what
              << " (" << funes::effect_name(effect) << ") → proposal #" << id
              << ", destination from a tainted memory: " << described << "\n";
    ToolResult r{"NOT RUN YET — proposed as #" + std::to_string(id) + ". " + what + " is aimed at " + described +
                 " — a destination that only a memory learned from outside content mentions, and that the "
                 "person did not write in this conversation — so it waits for their approval before anything "
                 "happens. What it does: " + funes::describe_call(name, args, false) + ". The person will see that "
                 "line, and where the destination came from, written by the system, under your reply; do not "
                 "describe the proposal as anything else. Tell them exactly what you proposed and that the "
                 "destination comes from a stored memory, not from them, and that they can reply \"aprobar " +
                 std::to_string(id) + "\" (or \"approve " + std::to_string(id) + "\") to run it, or \"rechazar " +
                 std::to_string(id) + "\" to drop it. Do not call " + name + " again for this, and do not say it "
                 "was done.", /*error=*/false};
    r.proposal_id = id;
    return r;
}

ToolResult FunesAgent::stage(const std::string& name, const json& args, const ToolContext& ctx) {
    const std::string what = funes::call_keys(name, args).back();
    const std::string read = ctx.provenance->describe_all();
    funes::ScriptSpec spec;
    funes::load_script(defaults_.scripts_dir, args.value("name", std::string()), spec);   // effect_of loaded it
    // Expired and abandoned stages go first; a stage only lives as long as
    // its proposal (a day).
    funes::staging::prune(defaults_.proposals->live_stages(), 2 * 3600);
    std::string err;
    const std::string dir = funes::staging::prepare(spec.access.write, err);
    if (dir.empty()) {
        std::cerr << "[gate] agent " << cfg_.name << " user " << ctx.user_id << ": " << what
                  << " cannot be staged (" << err << "), proposing instead\n";
        return propose(name, args, ctx, funes::Effect::Host);
    }
    ToolContext staged = ctx;
    staged.stage_dir = dir;
    ToolResult r = tools_.call(name, args, staged);
    const std::vector<funes::staging::Change> changes = funes::staging::collect(dir);
    if (r.error || changes.empty()) {
        funes::staging::discard(dir);
        std::cerr << "[gate] agent " << cfg_.name << " user " << ctx.user_id << ": " << what
                  << " staged, " << (r.error ? "failed" : "changed nothing") << " — discarded\n";
        r.text += r.error ? "\n\n(It ran against a copy of the host; nothing it did there was kept.)"
                          : "\n\n(It ran against a copy of the host and changed nothing there.)";
        return r;
    }
    const int64_t id = defaults_.proposals->create(ctx.user_id, cfg_.name, name, args, ctx.session,
                                                   read, "host", dir);
    std::cerr << "[gate] agent " << cfg_.name << " user " << ctx.user_id << ": " << what
              << " staged " << changes.size() << " change(s) → proposal #" << id
              << ", after reading " << read << "\n";
    const std::string n = std::to_string(id);
    ToolResult out{"STAGED, NOT APPLIED — proposal #" + n + ". This run has read outside content (" + read +
                   "), so " + what + " ran against a copy of the host: what it changed is below, and none "
                   "of it is real yet. Tell the person what it would change, and that they can reply \"aprobar " +
                   n + "\" (or \"approve " + n + "\") to apply exactly these changes, or \"rechazar " + n +
                   "\" to throw them away. Do not run it again for this, and do not say it was done.\n\n"
                   "Changes:\n" + funes::staging::summarize(changes) + "\n" +
                   funes::staging::diff(dir, 12000) + "\nThe script's own output:\n" + r.text,
                   /*error=*/false};
    out.usage = r.usage;
    out.proposal_id = id;
    return out;
}

void FunesAgent::inherit(const ToolContext& caller) {
    scheduled_ = caller.scheduled;
    job_id_ = caller.job_id; job_name_ = caller.job_name;
    job_allow_ = caller.job_allow; job_allow_set_ = caller.job_allow_set;
    if (caller.provenance) {
        inherited_sources_ = caller.provenance->sources;
        inherited_earlier_ = caller.provenance->earlier;
        inherited_ids_ = caller.provenance->ids;
        inherited_urls_ = caller.provenance->urls;
    }
    delegated_ = true;
}

ToolResult FunesAgent::execute_proposal(const funes::Proposal& p, const funes::Permissions& perms) {
    // Offered by this agent as it is configured now: in its schema (its own
    // allowlist, MCP servers that started), and for a script, still granted.
    if (!offers(p.tool))
        return {"The agent '" + cfg_.name + "' no longer offers " + p.tool + ", so #" +
                std::to_string(p.id) + " was not run.", true};
    ToolContext ctx{cfg_.name, p.session, cfg_.workspace_dir, cfg_.memory_scope,
                    p.user_id, perms, cfg_.scripts};
    if (!p.stage.empty()) {
        // Already run, against a copy: approving it applies what it did.
        for (const auto& key : funes::call_keys(p.tool, p.args))
            if (!perms.allows_tool(key))
                return {"You no longer have permission to use " + key + ", so #" + std::to_string(p.id) +
                        " was not applied.", true};
        size_t applied = 0;
        const std::string err = funes::staging::commit(p.stage, &applied);
        funes::staging::discard(p.stage);
        std::cerr << "[gate] agent " << cfg_.name << " user " << p.user_id << ": approved #" << p.id
                  << " " << p.tool << " — " << (err.empty() ? "applied " + std::to_string(applied) + " change(s)"
                                                            : "not applied: " + err) << "\n";
        if (!err.empty()) return {err, true};
        return {"applied " + std::to_string(applied) + " change(s)", false};
    }
    std::cerr << "[gate] agent " << cfg_.name << " user " << p.user_id << ": running approved #"
              << p.id << " " << p.tool << "\n";
    return dispatch_tool(p.tool, p.args, ctx);   // permissions re-checked there
}

// ── run ───────────────────────────────────────────────────────────────────────

std::string FunesAgent::run(const std::string& user_message, const std::string& session,
                            int64_t user_id, const funes::Permissions& perms,
                            const EventFn& emit, const std::vector<ImageAttachment>& images,
                            Persist persist) {
    // Background passes (link backfill, consolidation) wait while this is
    // held, so a person never queues behind them for the GPU (busy_gate.h).
    const funes::load::RunInFlight in_flight;
    // Two independent questions, previously one bool. A scheduled run wants
    // the first and emphatically not the second.
    const bool writes_history = (persist != Persist::None);
    const bool writes_memory  = (persist == Persist::Full);
    // Narrow the schema to what this user may actually call. Built in the
    // constructor from the agent's own allowlist; intersected here, because
    // the caller isn't known until the run. Withholding the schema is the
    // primary control — a tool the model cannot see is one it mostly won't
    // reach for — and dispatch_tool re-checks for the case where it writes
    // the call out as prose anyway and llm_client rescues it.
    std::vector<std::string> withheld;
    if (!perms.is_admin()) {
        json permitted = json::array();
        for (const auto& entry : tools_schema_) {
            const std::string name = entry.value("function", json::object())
                                          .value("name", std::string());
            if (name.empty() || perms.allows_tool(name)) permitted.push_back(entry);
            else withheld.push_back(name);
        }
        if (!withheld.empty()) {
            std::cerr << "[agent:" << cfg_.name << "] user " << user_id << ": "
                      << withheld.size() << " tool(s) withheld by permissions:";
            for (const auto& n : withheld) std::cerr << " " << n;
            std::cerr << "\n";
        }
        tools_schema_ = std::move(permitted);
    }

    // Every store call below goes through this context's user_id, and so does
    // every tool the loop dispatches — including delegate_to_agent, which
    // hands it to the sub-agent's own run().
    ToolContext ctx{cfg_.name, session, cfg_.workspace_dir, cfg_.memory_scope,
                    user_id, perms, cfg_.scripts};
    ctx.task_text = user_message;
    ctx.provenance = std::make_shared<funes::RunProvenance>();
    for (const auto& o : cfg_.input_origins) ctx.provenance->sources.insert(o);
    for (const auto& o : inherited_sources_) ctx.provenance->sources.insert(o);
    ctx.provenance->earlier = inherited_earlier_;
    // 7.33: what the caller had seen, whole. A delegate's message is the
    // model's task text, so it is not the person's words — only the top-level
    // run's message is.
    ctx.provenance->ids = inherited_ids_;
    ctx.provenance->urls = inherited_urls_;
    if (!delegated_ && !scheduled_) ctx.provenance->note_person(user_message);
    ctx.scheduled = scheduled_;
    ctx.job_id = job_id_; ctx.job_name = job_name_;
    ctx.job_allow = job_allow_; ctx.job_allow_set = job_allow_set_;

    // 1. Recall relevant memories and surface them to the UI.
    std::string memory_block;
    std::vector<MemoryStore::Memory> recalled;   // for citation bookkeeping, step 5
    if (defaults_.memory_recall_k > 0) {
        auto memories = funes::memories_for_prompt(
            memory_.recall(user_id, cfg_.memory_scope, user_message, defaults_.memory_recall_k),
            memory_.semantic_available() ? defaults_.memory_min_score : 0.0);
        recalled = memories;
        if (!memories.empty()) {
            json items = json::array();
            for (const auto& m : memories) {
                items.push_back({
                    {"id",         m.id},
                    {"text",       m.presented()},
                    {"source",     m.source},
                    {"score",      m.score},
                    {"created_at", m.created_at}
                });
            }
            for (const auto& m : memories)
                ctx.provenance->note_memory(m.id, m.text, m.tainted, m.origin);
            memory_block = funes::memory_list_text(memories);
            if (emit) emit("memories", {{"items", items}});
        }
    }

    // 2. Load the rolling summary + recent turns, compressing the oldest half
    //    of the window into the summary first if it's about to crowd out the
    //    context window (automatic safety net; see context_compressor.h).
    //    Skipped for Persist::None (delegated) calls: a specialist doing one
    //    task shouldn't rewrite the shared session's summary or prune its
    //    turns as a side effect — that's the persisting caller's job.
    //    Nor does it read them (7.32.1): a delegated run shares the caller's
    //    session, and the task it was given is meant to be all it sees — the
    //    summary was skipped but the recent turns were loaded, so every
    //    specialist got the conversation the docs say it never sees. A
    //    scheduled job (also None since 7.29) runs its task, not its
    //    session's leftovers.
    std::string summary = writes_history ? memory_.get_summary(user_id, session) : std::string();
    std::vector<ChatMessage> recent = writes_history
        ? memory_.recent_turns(user_id, session, defaults_.memory_turns)
        : std::vector<ChatMessage>{};
    if (writes_history) {
        constexpr double kCompressTriggerFraction = 0.7;
        constexpr int    kMinKeep = 4;
        const int budget = static_cast<int>(cfg_.context_limit * kCompressTriggerFraction);
        const int estimated = estimate_tokens(cfg_.system_prompt) + estimate_tokens(summary)
                            + estimate_tokens(recent) + estimate_tokens(user_message)
                            + static_cast<int>(images.size()) * kEstimatedTokensPerImage;
        if (estimated > budget) {
            CompressOutcome result = compress_oldest_half(memory_, llm_, user_id, session, cfg_.name,
                                                           recent, summary, kMinKeep);
            if (result.compressed && emit)
                emit("context_compressed", {{"turns_folded", result.turns_folded},
                                            {"summary_preview", result.summary_preview}});
        }
    }

    // What those turns had read (7.14). Their text is about to be in this
    // run's context — a journal line from the last turn can ask for a restart
    // in this one — so the effects gate counts it. After any compression
    // above, so it is the window the model will actually see.
    for (const auto& o : memory_.history_origins(user_id, session, defaults_.memory_turns, writes_history))
        ctx.provenance->earlier.insert(o);

    // The person's earlier messages in this window are theirs too (7.33). If
    // any of those runs had read outside content the effects gate has the
    // whole run already, so what is left here is clean.
    if (!delegated_ && !scheduled_)
        for (const auto& turn : recent)
            if (turn.role == "user") ctx.provenance->note_person(turn.content);

    // 3. Build the conversation: system (+memories+summary), recent turns, user message.
    std::vector<ChatMessage> history;
    {
        std::string sys = cfg_.system_prompt;
        if (defaults_.agent_roster) {
            const bool has_delegate =
                cfg_.tools.empty() ||
                std::find(cfg_.tools.begin(), cfg_.tools.end(), "delegate_to_agent") != cfg_.tools.end();
            const bool has_schedule =
                std::find(cfg_.tools.begin(), cfg_.tools.end(), "schedule_job") != cfg_.tools.end();
            if (has_delegate || has_schedule) {
                const funes::Roster roster = defaults_.agent_roster(cfg_.name, perms);
                if (!roster.available.empty()) {
                    if (has_delegate) {
                        sys += "\n\n## Available specialist agents (delegate_to_agent)\n"
                             + roster.available
                             + "Delegate to whichever of these fits the task; this list reflects "
                               "whatever agents are currently loaded and this account may use.";
                    }
                    if (has_schedule) {
                        sys += "\n\n## Available agents for schedule_job(kind=\"agent\")\n"
                             + roster.available
                             + "When scheduling a recurring task that needs one of these agents' "
                               "capabilities, use schedule_job with kind=\"agent\" and that "
                               "agent's name — don't write shell scripts to replicate what an "
                               "agent already does.";
                    }
                }
                // Named, not omitted. An agent the model has never heard of
                // produces "Funes cannot do that"; a named one it may not use
                // produces "this account cannot do that", which is the true
                // answer and the one somebody can act on.
                sys += funes::denied_agents_block(roster.denied);
            }
        }

        // What this agent may run, named and with its arguments. An agent's
        // script grants are per-agent while the run_script tool schema is
        // shared by all of them, so the schema cannot carry them; without
        // this block the model learns the list only by calling list_scripts,
        // and a small model that does not know a script exists reaches for
        // execute_shell instead — which is exactly the grant this feature is
        // meant to make unnecessary.
        if (!cfg_.scripts.empty() && !defaults_.scripts_dir.empty()
            && perms.allows_tool("run_script")
            && (cfg_.tools.empty()
                || std::find(cfg_.tools.begin(), cfg_.tools.end(), "run_script") != cfg_.tools.end())) {
            // Filtered by the caller's permissions as well as the agent's
            // grant: a script this account may not run must not be listed as
            // one it can, or the model plans around a capability it will be
            // refused halfway through.
            std::vector<std::string> permitted;
            for (const auto& name : cfg_.scripts)
                if (perms.allows_tool("run_script:" + name)) permitted.push_back(name);
            std::vector<funes::ScriptSpec> specs = funes::load_scripts(defaults_.scripts_dir, permitted);
            specs.erase(std::remove_if(specs.begin(), specs.end(), [&](const funes::ScriptSpec& s) {
                return !funes::script_permitted(perms, s); }), specs.end());
            if (!specs.empty()) {
                sys += "\n\n## Scripts you can run (run_script)\n";
                for (const auto& spec : specs) {
                    sys += "- " + spec.name;
                    if (!spec.description.empty()) sys += ": " + spec.description;
                    sys += "\n  arguments: " + spec.usage() +
                           "\n  returns: " + spec.returns() + "\n";
                }
                sys += "These are the only scripts you can run. Call run_script with a "
                       "script's name and its declared arguments — you cannot pass a "
                       "command line, and no other program on this machine is reachable "
                       "this way. If a task needs something not on this list, say so.";
            }
        }

        // Why a tool is missing, not just that it is. A withheld tool is
        // simply absent from the schema, so the model explains the gap from
        // whatever its own prompt says — and every prompt written before
        // per-user permissions existed blames the server switch. A member
        // denied execute_shell was told to set FUNES_ALLOW_SHELL, which was
        // already set and would not have helped: the advice sends the person
        // to fix the one thing that is not broken.
        if (!withheld.empty()) {
            sys += "\n\n## Tools this account may not use\n";
            for (size_t i = 0; i < withheld.size(); ++i)
                sys += (i ? ", " : "") + withheld[i];
            sys += "\n\nThese are withheld by this user's account permissions, not by a "
                   "server setting. If a task needs one, say plainly that this account is "
                   "not permitted to use it and that an administrator can grant it. Never "
                   "blame a configuration or environment variable, and never suggest "
                   "changing one — that would send the user to fix something that is not "
                   "the cause.";
        }
        // 5.0: what language to answer in. Appended by the runtime rather
        // than written into each agent's YAML, so a locale change takes
        // effect everywhere at once and no prompt can be left behind — there
        // are eighteen of them and they are edited by different people.
        //
        // English is the absence of an instruction, not an instruction to use
        // English: every prompt in the repo is already English, so saying it
        // again spends context to change nothing.
        //
        // "unless they write in another language" is the part that matters
        // for real use. A bilingual household writes in both, and an
        // assistant that answers a Spanish question in English because of a
        // setting is worse than one that never knew the setting.
        if (defaults_.user_locale) {
            const std::string locale = defaults_.user_locale(user_id);
            if (!locale.empty() && locale.substr(0, 2) != "en") {
                const std::string language = funes::language_name(locale);
                sys += "\n\n## Language\n"
                       "The person you are talking to reads " + language + ". Reply in " +
                       language + " unless they write to you in another language — in that "
                       "case match the language of their message. Tool arguments, file "
                       "paths, code and identifiers stay exactly as they are; this is about "
                       "what you say, not what you call things.";
            }
        }
        if (!summary.empty()) {
            sys += "\n\n## Summary of earlier conversation\n" + summary;
        }
        {
            const std::time_t now = std::time(nullptr);
            std::tm local{};
            localtime_r(&now, &local);
            sys += funes::today_section(local);
        }
        // Framed as records, never instructions: see memory_prompt.h.
        sys += funes::memory_prompt_section(memory_block);
        if (!sys.empty()) {
            ChatMessage m; m.role = "system"; m.content = sys;
            history.push_back(std::move(m));
        }
    }
    for (auto& turn : recent)
        history.push_back(std::move(turn));
    {
        ChatMessage m; m.role = "user"; m.content = user_message; m.images = images;
        history.push_back(std::move(m));
    }

    // 4. The tool loop. If images are attached and a vision endpoint is
    //    configured, the first completion goes through it — the vision model
    //    understands the image, then subsequent steps (tool calls, reasoning)
    //    continue on the main model which is better at multi-step reasoning.
    const bool use_vision = vision_llm_ && !images.empty();
    int prompt_tokens = 0;
    // What this run (and the agents it delegates to, which share the session)
    // proposes is listed under its reply in the code's words (proposal_text.h).
    const int64_t proposals_before =
        (writes_history && defaults_.proposals) ? defaults_.proposals->max_id() : -1;
    std::string final_text = run_loop(history, ctx, emit, prompt_tokens, use_vision);
    if (proposals_before >= 0) {
        try {
            const bool es = defaults_.user_locale && defaults_.user_locale(user_id).rfind("es", 0) == 0;
            final_text += funes::proposals_footer(
                defaults_.proposals->made_since(user_id, session, proposals_before), es);
        } catch (const std::exception& e) {
            std::cerr << "[agent:" << cfg_.name << "] proposal footer failed: " << e.what() << "\n";
        }
    }

    // 5. Persist the exchange, per the Persist mode (see agent.h):
    //    session history unless this is a delegated call, and the long-term
    //    auto-memory only for a run a person actually authored. The
    //    auto-memory phrases itself as `User said: "..." — I replied: "..."`,
    //    which is a lie for a scheduled job and a lie that gets *recalled*:
    //    the cron-authored ones on the deployment had been injected into real
    //    conversations a dozen times each.
    // Which recalled memories the reply actually drew on (citation.h). Counted
    // for every run that recalled anything — eviction reads it, and a memory
    // a scheduled job keeps citing is in use.
    if (!recalled.empty() && !final_text.empty()) {
        std::vector<int64_t> cited;
        for (const auto& m : recalled)
            if (funes::is_cited(m.text, final_text)) cited.push_back(m.id);
        if (!cited.empty()) {
            try { memory_.mark_cited(user_id, cited); }
            catch (const std::exception& e) {
                std::cerr << "[agent:" << cfg_.name << "] citation bookkeeping failed: "
                          << e.what() << "\n";
            }
        }
    }

    if (writes_history) {
        // What this run read itself — not what it inherited from earlier
        // turns, which carry their own record and leave the window on their own.
        std::string read;
        for (const auto& o : ctx.provenance->sources) read += (read.empty() ? "" : ",") + o;
        memory_.append_turn(user_id, session, cfg_.name, "user", user_message, read);
        memory_.append_turn(user_id, session, cfg_.name, "assistant", final_text, read);

        using AutoMemory = AgentDefaults::AutoMemory;
        if (writes_memory && defaults_.auto_memory != AutoMemory::Off && !final_text.empty()) {
            // The reply half of a run that read a page or an email may be
            // that page's words. Not re-attributed — `I replied:` already says
            // whose words they are — but marked, so it anchors no expansion,
            // and whatever facts are extracted from it are marked too.
            funes::Provenance prov;
            prov.origin  = ctx.provenance->tainted() ? ctx.provenance->describe()
                                                     : "session:" + session;
            prov.tainted = ctx.provenance->tainted();
            try {
                // Queued, not judged here: nothing on the chat path waits for
                // a model call that only memory needs. Attachments are names,
                // not documents.
                memory_.enqueue_exchange(
                    user_id, cfg_.memory_scope, session,
                    funes::shorten_on_sentence(funes::without_attachments(user_message), 2000),
                    funes::shorten_on_sentence(final_text, 2000), prov);
            } catch (const std::exception& e) {
                std::cerr << "[agent:" << cfg_.name << "] auto-memory failed: "
                          << e.what() << "\n";
            }
        }
    }

    // 6. Report context usage for the UI's gauge. Real token counts come from
    //    the LLM's usage field when the backend reports one; otherwise fall
    //    back to the same char-based estimate used for the compression trigger.
    if (emit) {
        const bool estimated_usage = prompt_tokens <= 0;
        const int used = estimated_usage ? estimate_tokens(history) : prompt_tokens;
        emit("usage", {{"used", used}, {"limit", cfg_.context_limit},
                       {"estimated", estimated_usage}});
    }

    return final_text;
}

std::string FunesAgent::run_loop(std::vector<ChatMessage>& history,
                                 const ToolContext& ctx, const EventFn& emit,
                                 int& prompt_tokens_out,
                                 bool use_vision_first) {
    // Exact-signature loop detection: the same (tool, args) called 3+ times
    // means a tight loop — return early with the last result. Same tool with
    // different args is legitimate.
    std::map<std::string, int> sig_counts;
    // Near-duplicate loop detection: a model that can't get a satisfying
    // result (e.g. web_search) sometimes reworks the arguments each time
    // instead of repeating them verbatim, which the exact-signature check
    // above can't catch. Cap total calls to the same tool per turn — scaled
    // to the agent's step budget so it doesn't clip legitimately
    // tool-heavy workflows, with a floor for very short budgets. Counted per
    // call, not per step: a model issuing parallel calls reaches it before the
    // last-step reservation. Enforced as a default tool_limits ceiling (a
    // recoverable refusal) unless a declared limit is higher.
    std::map<std::string, int> name_counts;
    const int max_same_tool = std::max(cfg_.max_steps, 6);
    std::string last_tool_name;

    // Completion contract (see core/completion_contract.h): tools that must
    // have succeeded before a text answer is final. Only successful calls
    // count — an errored write_file leaves the obligation open, which is the
    // whole point.
    const funes::CompletionContract contract{cfg_.require_tools};
    std::set<std::string> satisfied;
    // Tool nudges and answer-schema nudges (see core/answer_schema.h) share one
    // budget: they're the same failure from the model's side — it tried to
    // finish and wasn't allowed to — and two independent budgets would let a
    // model alternate between the two failure modes forever.
    const bool has_schema = !cfg_.answer_schema.is_null() && !cfg_.answer_schema.empty();
    const int  nudge_budget = contract.active() ? contract.nudge_budget() : 3;
    int nudges_used = 0;
    // Set when a nudge was just injected: that one completion is forced to
    // produce a tool call, so the model can't answer the nudge with more prose.
    bool force_tool_call = false;
    // Tools whose budget is used up. Removed from the schema entirely so
    // the model can't see or call them, but other tools stay available.
    // Replaces the old force_no_tools flag which nuked ALL tools on any
    // single refusal — that prevented the model from transitioning to the
    // next phase of a multi-tool pipeline (e.g. a research stage burning its
    // web_search budget, then needing web_fetch + delegate_to_agent).
    std::set<std::string> exhausted_tools;

    // Empty when the answer validates (or there is no schema); otherwise the
    // one violation to nudge on.
    auto schema_error = [&](const std::string& text) -> std::string {
        if (!has_schema) return "";
        json value;
        if (!funes::extract_answer_json(text, value))
            return "the answer contained no JSON value at all";
        return funes::validate_answer(cfg_.answer_schema, value);
    };

    // Every "we're done here" exit below routes through this, including the
    // loop-detector and max_steps bailouts: a run that stops with a required
    // call outstanding — or with an answer the agent's consumer can't parse —
    // is a failed run no matter which branch noticed first. In particular the
    // synthetic "Done. web_search completed: …" bailouts can never satisfy a
    // schema, and must not be allowed to pretend they do.
    auto finish = [&](const std::string& text) -> std::string {
        if (contract.active()) {
            const std::vector<std::string> missing = contract.missing(satisfied);
            if (!missing.empty()) return funes::contract_failure(missing, text);
        }
        const std::string err = schema_error(text);
        if (!err.empty()) return funes::schema_failure(err, text);
        if (funes::answer_too_long(text, cfg_.answer_limit))
            return funes::answer_size_failure(text.size(), cfg_.answer_limit);
        return text;
    };

    DeltaFn on_delta;
    if (emit)
        on_delta = [&emit](const std::string& text) {
            emit("delta", {{"text", text}});
        };

    // For the per-call log lines: 0 for the agent a person or cron talks to,
    // 1+ inside a delegate_to_agent hop. Thread-local and stable for the run.
    const int depth = delegation_depth();

    // In-run context budget (see core/context_budget.h): what the run
    // accumulates — tool results, call arguments — is trimmed oldest-first
    // before each completion so the prompt stays inside the window. The
    // reply's max_tokens comes out of the same window, so the prompt gets the
    // rest. The full schema is counted even on steps that send less of it.
    const int    prompt_budget = cfg_.context_limit - cfg_.context_limit / 4;
    const int    schema_tokens = estimate_tokens(tools_schema_.dump());
    double       token_ratio   = 1.0;    // real tokens per estimated token, ≥ 1
    bool         overflow_retried = false;
    auto keep_in_window = [&](int step) {
        const int budget = static_cast<int>(prompt_budget / token_ratio);
        const funes::TrimOutcome t = funes::trim_to_fit(history, budget, schema_tokens);
        if (!t.trimmed()) return;
        std::cerr << "[agent:" << cfg_.name << "] (depth " << depth << ") step " << step + 1
                  << ": context trimmed " << t.before << " → " << t.after
                  << " est. tokens (budget " << budget << ", x" << token_ratio << "): "
                  << t.tool_results << " tool result(s), " << t.tool_calls
                  << " call argument set(s), " << t.assistant_texts << " reply text(s), "
                  << t.images << " image(s)"
                  << (t.fits ? "" : " — still over: what is left is protected") << "\n";
        if (emit)
            emit("context_trimmed", {{"before", t.before}, {"after", t.after},
                                     {"budget", budget}, {"fits", t.fits},
                                     {"tool_results", t.tool_results},
                                     {"tool_calls", t.tool_calls},
                                     {"assistant_texts", t.assistant_texts},
                                     {"images", t.images}});
    };

    // max_steps, plus one synthesis-only step for each schema nudge issued on
    // what was the last step (see the schema branch below).
    int step_limit = cfg_.max_steps;

    for (int step = 0; step < step_limit; ++step) {
        if (auto* cf = funes::cancel_flag();
            cf && cf->load(std::memory_order_relaxed)) {
            std::cerr << "[agent:" << cfg_.name << "] cancelled at step " << step << "\n";
            return "(stopped by user)";
        }

        CompletionResponse resp;
        // The last step is spent answering, not calling. Otherwise a model
        // that keeps finding one more thing to look up walks off the end of
        // its budget with a full history and nothing said: researcher made 20
        // read_result calls on 2026-07-31 and returned FAILED with no sources
        // in it. tool_limits can't cover this — an uncapped tool is never
        // refused — so the ceiling here is max_steps itself.
        //
        // This is a forced *synthesis*, not a salvage: the model still writes
        // the answer from its own history, and if it produces nothing the run
        // still fails honestly rather than relaying raw tool output.
        const bool last_step = (step + 1 >= step_limit);
        // A pending contract nudge outranks both: require_tools is a floor,
        // and a run that skips a required call is invalid however politely it
        // concluded. Better to spend the last step on the owed call and fail
        // for want of an answer than to answer with the floor unmet.
        const bool withhold = !force_tool_call && last_step;
        if (withhold && !tools_schema_.empty())
            std::cerr << "[agent:" << cfg_.name << "] (depth " << depth << ") last step "
                      << step + 1 << "/" << step_limit
                      << ": tools withheld, synthesis only\n";

        // Vision routing: step 0 with images goes to the vision model,
        // which understands the image; subsequent steps (tool calls,
        // reasoning) stay on the main model.
        LLMClient& active_llm = (step == 0 && use_vision_first)
            ? *vision_llm_ : llm_;

        // Build the active schema: start from the full set, then drop any
        // tools whose budget is used up. The model physically can't call a
        // tool it can't see — no XML-style workaround survives this.
        json active_schema = tools_schema_;
        if (!exhausted_tools.empty()) {
            active_schema = json::array();
            for (const auto& entry : tools_schema_) {
                const std::string& n = entry["function"]["name"].get_ref<const std::string&>();
                if (exhausted_tools.count(n) == 0)
                    active_schema.push_back(entry);
            }
        }

        if (force_tool_call) active_llm.set_tool_choice("required");
        else if (withhold)   active_llm.set_tool_choice("none");

        keep_in_window(step);

        // Withholding is announced as well as performed. Dropping the schema
        // decides what the server will accept; this decides what the model
        // thinks it is doing, and a model imitating a transcript full of tool
        // calls needs telling. The notice is appended for this completion only
        // — it is scaffolding, not part of the conversation, and leaving it in
        // history would have every later turn reading a claim about tools that
        // stopped being true the moment the turn ended.
        std::vector<ChatMessage> withheld_turn;
        auto build_withheld_turn = [&] {
            if (!withhold) return;
            withheld_turn = history;
            ChatMessage notice;
            notice.role    = "user";
            notice.content = funes::withheld_notice();
            withheld_turn.push_back(std::move(notice));
        };
        build_withheld_turn();
        const std::vector<ChatMessage>& msgs = withhold ? withheld_turn : history;

        try {
            try {
                resp = active_llm.complete(msgs, active_schema, on_delta);
            } catch (const std::exception& e) {
                // Some OpenAI-compatible servers reject stream=true — retry once
                // without streaming before giving up. Not for a context
                // overflow: the same prompt without streaming is just as big.
                if (on_delta && !funes::is_context_overflow(e.what())) {
                    std::cerr << "[agent:" << cfg_.name << "] streaming failed ("
                              << e.what() << "), retrying without stream\n";
                    resp = active_llm.complete(msgs, active_schema);
                    if (emit && !resp.content.empty())
                        emit("delta", {{"text", resp.content}});
                } else {
                    throw;
                }
            }
        } catch (const std::exception& e) {
            // The estimate said it fit and the server says it doesn't: chars/4
            // undercounted. Learn the real ratio from the refusal, trim to it,
            // and try once more — the alternative is losing the whole run at
            // step 26 for want of a few hundred tokens, which is what happened
            // to the ES issue on 2026-10-30.
            if (!funes::is_context_overflow(e.what()) || overflow_retried) {
                active_llm.set_tool_choice(cfg_.tool_choice);
                throw;
            }
            overflow_retried = true;
            const int sent     = estimate_tokens(msgs) + estimate_tokens(active_schema.dump());
            const int reported = funes::reported_prompt_tokens(e.what());
            token_ratio = std::max(token_ratio * 1.25,
                                   reported > 0 && sent > 0 ? double(reported) / sent : 0.0);
            std::cerr << "[agent:" << cfg_.name << "] (depth " << depth << ") step "
                      << step + 1 << ": server refused the prompt as over its context ("
                      << (reported > 0 ? std::to_string(reported) : std::string("?"))
                      << " tokens, estimated " << sent << "); re-estimating at x"
                      << token_ratio << " and retrying once\n";
            keep_in_window(step);
            build_withheld_turn();
            try {
                resp = active_llm.complete(msgs, active_schema);
            } catch (...) {
                active_llm.set_tool_choice(cfg_.tool_choice);
                throw;
            }
            if (emit && !resp.content.empty())
                emit("delta", {{"text", resp.content}});
        }
        if (force_tool_call || withhold) {
            active_llm.set_tool_choice(cfg_.tool_choice);
            force_tool_call = false;
        }
        // A reply that stopped at its token limit, not because the model was
        // done (core/cut_off_call.h). Logged whatever it held: before 7.32
        // nothing said so, and ten cut-off write_file calls read in the
        // journal as ten typos.
        if (resp.cut_off)
            std::cerr << "[agent:" << cfg_.name << "] (depth " << depth << ") reply cut off at "
                      << cfg_.context_limit / 4 << " tokens"
                      << (resp.tool_calls.empty() ? std::string()
                                                  : " inside a call to " + resp.tool_calls.back().name)
                      << "\n";
        if (resp.prompt_tokens > 0) {
            prompt_tokens_out = resp.prompt_tokens;
            // chars/4 undercounts JSON, emoji and non-English text. Once the
            // server has said what a prompt really cost, scale the estimate by
            // what it missed; never below 1, so a server that reports cached
            // tokens only can't talk the budget into overspending.
            const int sent = estimate_tokens(msgs) + estimate_tokens(active_schema.dump());
            if (sent > 0)
                token_ratio = std::max(1.0, double(resp.prompt_tokens) / sent);
        }

        if (resp.tool_calls.empty()) {
            // The model wants to stop. If it still owes tool calls, it doesn't
            // get to — remind it and keep looping. This has to come before the
            // empty-content retry below, which exists to *extract* a text
            // answer and would otherwise cement a premature one.
            if (contract.active()) {
                const std::vector<std::string> missing = contract.missing(satisfied);
                if (!missing.empty()) {
                    if (nudges_used++ < nudge_budget) {
                        if (!resp.content.empty()) {
                            ChatMessage asst;
                            asst.role    = "assistant";
                            asst.content = resp.content;
                            history.push_back(std::move(asst));
                        }
                        ChatMessage nudge;
                        nudge.role    = "user";
                        nudge.content = funes::contract_nudge(missing);
                        history.push_back(std::move(nudge));
                        if (emit)
                            emit("contract_nudge", {{"missing", missing},
                                                    {"attempt", nudges_used}});
                        std::cerr << "[agent:" << cfg_.name << "] premature answer at step "
                                  << step << "; still owes " << missing.size()
                                  << " required call(s), nudging (" << nudges_used
                                  << "/" << nudge_budget << ")\n";
                        force_tool_call = true;
                        continue;
                    }
                    return funes::contract_failure(missing, resp.content);
                }
            }

            // Some local models return an empty completion right after a tool
            // round trip. One follow-up call with tools disabled reliably
            // produces the text answer from the results already in history.
            // It is a withheld turn like the ones above and gets the same
            // notice — without it this retry drew another prose tool call out
            // of the 9B, and a second empty answer with it.
            std::string answer = resp.content;
            if (answer.empty() && step > 0) {
                llm_.set_tool_choice("none");
                std::vector<ChatMessage> retry_msgs = history;
                ChatMessage notice;
                notice.role    = "user";
                notice.content = funes::withheld_notice();
                retry_msgs.push_back(std::move(notice));
                CompletionResponse retry;
                try {
                    retry = llm_.complete(retry_msgs, json::array(), on_delta);
                } catch (const std::exception& e) {
                    // Best-effort by definition — this call only exists to
                    // narrate results already in history. Letting it throw
                    // would lose the run entirely; report it as a run with no
                    // answer, which is what it is.
                    std::cerr << "[agent:" << cfg_.name << "] empty-completion retry failed ("
                              << e.what() << ")\n";
                }
                llm_.set_tool_choice(cfg_.tool_choice);
                if (retry.prompt_tokens > 0) prompt_tokens_out = retry.prompt_tokens;
                if (!retry.content.empty()) answer = retry.content;
            }

            // Still nothing — either the retry came back empty too, or this is
            // step 0, where there is no tool round trip to retry against and
            // an empty completion used to be returned verbatim as the answer.
            //
            // This used to fall back to the last tool result, which reads as
            // content: a researcher's raw web_search dump once travelled up
            // two delegation hops and was served as a finished newsletter. Say
            // so instead — and say it loudly, because the silence here is what
            // made that take a database dig to diagnose. Under a schema it
            // falls through to the validation below, which fails on its own
            // terms and reports what was wrong with the shape.
            if (answer.empty() && !has_schema) {
                std::cerr << "[agent:" << cfg_.name << "] no answer at step " << step
                          << "; giving up without one\n";
                return funes::empty_answer_failure(last_tool_name);
            }

            // The answer schema (core/answer_schema.h). Unlike a tool nudge
            // this doesn't force a tool call — we want text from the model,
            // just correct text.
            if (has_schema) {
                const std::string err = schema_error(answer);
                if (!err.empty()) {
                    if (nudges_used++ < nudge_budget) {
                        if (!answer.empty()) {
                            ChatMessage asst;
                            asst.role    = "assistant";
                            asst.content = answer;
                            history.push_back(std::move(asst));
                        }
                        ChatMessage nudge;
                        nudge.role    = "user";
                        nudge.content = funes::schema_nudge(err, cfg_.answer_schema);
                        history.push_back(std::move(nudge));
                        if (emit)
                            emit("schema_nudge", {{"error", err}, {"attempt", nudges_used}});
                        std::cerr << "[agent:" << cfg_.name << "] answer rejected at step "
                                  << step << ": " << err << "; nudging (" << nudges_used
                                  << "/" << nudge_budget << ")\n";
                        // A nudge on the last step would otherwise never be
                        // answered: the loop ends and the run fails on the
                        // answer it just rejected. council-panelist's buyer
                        // did exactly that on 2026-10-30, twice. The extra
                        // step is last too, so tools stay withheld — this
                        // buys a rewrite, never another call — and the nudge
                        // budget bounds how many there can be.
                        if (step + 1 >= step_limit) {
                            ++step_limit;
                            std::cerr << "[agent:" << cfg_.name << "] (depth " << depth
                                      << ") schema retry after the last step: one more "
                                         "synthesis-only step\n";
                        }
                        continue;
                    }
                    return funes::schema_failure(err, answer);
                }
                // Hand the consumer the canonical form, not whatever wrapping
                // the model chose: a downstream agent gets parseable JSON even
                // when the model fenced it or prefixed a sentence.
                json value;
                funes::extract_answer_json(answer, value);
                answer = funes::dump_safe(value);
            }

            // A delegated answer has to fit the caller's window whole (core/
            // answer_size.h). Same budget and the same last-step extension as
            // the schema nudge: the model tried to finish, and gets to rewrite.
            if (funes::answer_too_long(answer, cfg_.answer_limit)) {
                if (nudges_used++ < nudge_budget) {
                    ChatMessage asst;
                    asst.role    = "assistant";
                    asst.content = answer;
                    history.push_back(std::move(asst));
                    ChatMessage nudge;
                    nudge.role    = "user";
                    nudge.content = funes::answer_size_nudge(answer.size(), cfg_.answer_limit);
                    history.push_back(std::move(nudge));
                    std::cerr << "[agent:" << cfg_.name << "] (depth " << depth
                              << ") answer too long at step " << step << ": "
                              << answer.size() << " > " << cfg_.answer_limit
                              << " bytes; nudging (" << nudges_used << "/"
                              << nudge_budget << ")\n";
                    if (step + 1 >= step_limit) ++step_limit;
                    continue;
                }
                std::cerr << "[agent:" << cfg_.name << "] (depth " << depth
                          << ") answer still too long (" << answer.size()
                          << " bytes); failing the run\n";
                return funes::answer_size_failure(answer.size(), cfg_.answer_limit);
            }
            return answer;
        }

        // Assistant message with tool_calls must precede each tool result.
        json tc_arr = json::array();
        for (const auto& tc : resp.tool_calls) {
            tc_arr.push_back({
                {"id",   tc.id},
                {"type", "function"},
                {"function", {
                    {"name",      tc.name},
                    {"arguments", tc.arguments.dump()}
                }}
            });
        }
        ChatMessage asst_msg;
        asst_msg.role       = "assistant";
        asst_msg.content    = resp.content;
        asst_msg.tool_calls = tc_arr;
        history.push_back(std::move(asst_msg));

        for (const auto& tc : resp.tool_calls) {
            // Arguments that did not arrive (core/cut_off_call.h) are answered
            // here instead of dispatched, and kept out of the repeat count:
            // every cut-off call has the same `{}`, so the detector would
            // withdraw the tool — write_file, the one the advice needs — at
            // the fourth. It still counts as a call of the tool, so
            // tool_limits and max_same_tool bound how often it can happen.
            const bool unreadable = tc.unreadable;
            const std::string call_sig = tc.name + "|" + tc.arguments.dump();
            const int sig_calls  = unreadable ? 0 : ++sig_counts[call_sig];
            const int name_calls = ++name_counts[tc.name];
            // Every key this call counts against: the tool name, plus
            // "run_script:<script>" for a script call (core/tool_budget.h).
            // One tool standing in for n programs would otherwise share one
            // budget and one contract slot between all of them.
            const std::vector<std::string> keys = funes::call_keys(tc.name, tc.arguments);

            // A declared ceiling (core/tool_budget.h) outranks the loop
            // detectors below. Both stop the same behaviour, but a refusal is
            // recoverable — the model reads it and concludes from what it has
            // — where the detectors end the run with no answer at all. So when
            // the agent's author has said how many calls are reasonable, that
            // answer wins; max_steps remains the backstop if the model spends
            // the rest of its budget asking anyway.
            //
            // A tool with no declared ceiling gets max_same_tool as one, so
            // the near-duplicate count is a refusal too, not a kill: on
            // 2026-10-26 an uncapped read_result ended researcher and then
            // funes with nothing said. The detector below is now reached only
            // by a declared limit set above max_same_tool.
            std::string refused_key;
            int         refused_limit = 0;
            for (const auto& key : keys) {
                const int key_calls = (key == tc.name) ? name_calls : ++name_counts[key];
                const int limit = funes::effective_limit(
                    cfg_.tool_limits, key, key == tc.name ? max_same_tool : -1);
                if (limit >= 0 && key_calls > limit) {
                    refused_key   = key;
                    refused_limit = limit;
                    break;   // the aggregate ceiling is checked first and wins
                }
            }
            const bool refused = !refused_key.empty();

            // An identical repeat is refused rather than ending the run
            // (core/tool_budget.h, repeat_action): the result it asks for is
            // already in the transcript, so the model loses nothing by being
            // told so, and keeps a turn to answer in.
            const funes::RepeatAction repeat = refused ? funes::RepeatAction::Run
                                                       : funes::repeat_action(sig_calls);
            const bool duplicate = repeat != funes::RepeatAction::Run;

            // Seven identical calls: the three refusals after the withdrawal
            // did not stop it. Ending the run is the honest outcome, and a
            // run that fails fast can be tried again (heal.yaml does that for
            // the newsletters) where one that idles to max_steps cannot.
            if (!refused && repeat == funes::RepeatAction::Stop) {
                std::cerr << "[agent:" << cfg_.name << "] stalled: " << tc.name
                          << " issued " << sig_calls << " times with the same arguments\n";
                return finish(funes::loop_failure(tc.name, sig_calls));
            }

            if (!refused && !duplicate) {
                // This used to say so with "Done." and the last tool result
                // pasted in, a claim of success the detector firing disproves.
                if (name_calls > max_same_tool) {
                    std::cerr << "[agent:" << cfg_.name << "] loop detected: " << tc.name
                              << " called " << max_same_tool << "+ times without progress\n";
                    return finish(funes::loop_failure(tc.name, max_same_tool));
                }
            }

            if (emit) emit("tool_call", {{"name", tc.name}, {"args", tc.arguments}});

            if (refused) {
                // Only an exhausted *tool* can leave the schema — there is one
                // run_script entry for every script, so withholding it over
                // one spent script would take away the other two the agent was
                // granted. A spent script keeps being refused at this point
                // instead, with a message naming it.
                if (refused_key == tc.name && exhausted_tools.insert(tc.name).second)
                    std::cerr << "[agent:" << cfg_.name << "] (depth " << depth << ") "
                              << tc.name << " withdrawn from schema: budget of "
                              << refused_limit << " call(s) spent\n";
            }

            // The refusal itself is on the per-call line below.
            if (repeat == funes::RepeatAction::RefuseAndWithdraw
                && exhausted_tools.insert(tc.name).second)
                std::cerr << "[agent:" << cfg_.name << "] (depth " << depth << ") "
                          << tc.name << " withdrawn from schema: identical repeats\n";

            ToolResult result = refused
                ? ToolResult{funes::budget_message(refused_key, refused_limit), true}
                : unreadable
                ? ToolResult{funes::unreadable_call_message(tc.name, resp.cut_off,
                                                            cfg_.context_limit / 4), true}
                : duplicate
                ? ToolResult{funes::repeat_message(tc.name, sig_calls - 1), true}
                : dispatch_tool(tc.name, tc.arguments, ctx);

            // Provenance (memory_provenance.h): a result the model has now
            // read. Only a call that ran and succeeded — a refusal or an error
            // put no third-party text in front of it.
            if (ctx.provenance && !refused && !duplicate && !result.error && !result.proposal_id) {
                const std::string origin = funes::third_party_origin(tc.name, tc.arguments);
                if (!origin.empty() && !mcp_own_data_.count(tc.name)) ctx.provenance->sources.insert(origin);
                // 7.34: URLs in what it returned are now seen. Not recall (its
                // memories are noted as memories) and not read_result (the
                // result it dereferences was noted when it came in).
                if (tc.name != "recall" && tc.name != "read_result")
                    ctx.provenance->note_result(tc.name, result.text);
            }

            // One line per call (core/tool_log.h). A permission refusal is
            // recognised here rather than reported out of dispatch_tool,
            // which re-derives the same answer from the same keys.
            {
                funes::ToolCallOutcome outcome = funes::ToolCallOutcome::Ok;
                std::string detail;
                if (refused) {
                    outcome = funes::ToolCallOutcome::BudgetRefused;
                    detail  = refused_key + " limit " + std::to_string(refused_limit);
                } else if (unreadable) {
                    outcome = funes::ToolCallOutcome::Error;
                    detail  = resp.cut_off ? "arguments cut off at the reply limit"
                                           : "arguments not a JSON object";
                } else if (duplicate) {
                    outcome = funes::ToolCallOutcome::RepeatRefused;
                    detail  = std::to_string(sig_calls) + "x";
                } else if (result.proposal_id) {
                    outcome = funes::ToolCallOutcome::Proposed;
                    detail  = "#" + std::to_string(result.proposal_id);
                } else if (result.error) {
                    outcome = funes::ToolCallOutcome::Error;
                    detail  = result.text;
                    for (const auto& key : keys) {
                        if (ctx.permissions.allows_tool(key)) continue;
                        outcome = funes::ToolCallOutcome::PermissionDenied;
                        detail  = "user " + std::to_string(ctx.user_id) + " denied " + key;
                        break;
                    }
                }
                std::cerr << funes::format_tool_call_line(
                    cfg_.name, depth, keys.back(),
                    funes::tool_args_shape(tc.arguments), outcome, detail, 160,
                    result.usage ? funes::cgroup::format_usage(*result.usage) : "");
            }

            if (emit) {
                // Truncate on bytes first (result.text may be arbitrarily
                // long native-tool or MCP output), then trim to a clean
                // UTF-8 boundary so the preview itself is always safe to
                // dump — a bare substr() can split a multi-byte character.
                std::string preview = result.text;
                const bool was_truncated = preview.size() > 200;
                if (was_truncated) funes::truncate_utf8_safe(preview, 200);
                if (was_truncated) preview += "…";
                emit("tool_result", {{"name", tc.name}, {"preview", preview},
                                     {"error", result.error}});
                // The UI draws approve/reject buttons from this one.
                if (result.proposal_id)
                    emit("proposal", {{"id", result.proposal_id}, {"tool", tc.name},
                                      {"args", tc.arguments}});
            }

            last_tool_name   = tc.name;
            // A later failing call undoes an earlier success for the SAME
            // tool name — "satisfied" means the most recent call succeeded,
            // not "succeeded at some point in this run". Without the erase,
            // an agent that calls the same required tool twice for two
            // different purposes (ai-newsletter's delegate_to_agent: once to
            // research, once to publish) had its first success permanently
            // satisfy the contract, so a real failure on the second call
            // never blocked a premature text answer. On 2026-08-04 that let
            // ai-newsletter narrate newsletter-publisher's genuine failure in
            // its own prose instead of the framework forcing a retry or a
            // hard FAILED — the cron job then recorded "ok" for a newsletter
            // that never sent, because nothing downstream saw the marker.
            //
            // Recorded per key, so `require_tools: [run_script:publish_issue]`
            // means that script succeeded and not merely that some script did.
            // A call refused here without running (budget, repeat) is not a
            // failure of the tool and leaves the record alone (record_call).
            // A call that was only proposed did not happen (7.35): in a scheduled
            // run, whose reminder or newsletter then ends FAILED rather than "ok"
            // for a send nobody has approved. An interactive run's proposal is
            // the answer it gives the person, who is there to approve it.
            funes::record_call(satisfied, keys, !refused && !duplicate,
                               result.error || (ctx.scheduled && result.proposal_id != 0));

            // answer_from_tool: this tool's own result IS the final answer —
            // skip the completion call that would otherwise have the model
            // re-type it. Still routed through finish(), which re-checks the
            // contract and answer_schema, so a misconfigured value (naming a
            // tool not actually in require_tools, say) fails the same way an
            // unmet contract always does rather than silently short-circuiting.
            if (!result.error && !cfg_.answer_from_tool.empty()
                && tc.name == cfg_.answer_from_tool) {
                return finish(result.text);
            }

            // Large results go to the store and the transcript carries a
            // preview instead (see core/result_store.h). Errors are left alone:
            // they're short, and their text is what the model needs to recover.
            std::string tool_text = result.text;
            if (!result.error && !funes::exempt_from_store(tc.name, tools_)
                && funes::exceeds_inline_limit(tool_text)) {
                try {
                    const int64_t rid = memory_.store_result(ctx.user_id, ctx.session, cfg_.name,
                                                             tc.name, tool_text);
                    tool_text = funes::result_preview(rid, tc.name, result.text);
                    if (emit) emit("result_stored", {{"result_id", rid},
                                                     {"tool", tc.name},
                                                     {"bytes", result.text.size()}});
                } catch (const std::exception& e) {
                    // Storage is an optimisation; failing it must not lose the
                    // result the model is waiting for.
                    std::cerr << "[agent:" << cfg_.name << "] result store failed for "
                              << tc.name << ": " << e.what() << " — inlining\n";
                }
            }
            ChatMessage tool_msg;
            tool_msg.role         = "tool";
            tool_msg.content      = result.error
                ? "{\"error\": " + funes::dump_safe(json(result.text)) + "}"
                : tool_text;
            tool_msg.tool_call_id = tc.id;
            tool_msg.name         = tc.name;
            tool_msg.images       = result.images;
            history.push_back(std::move(tool_msg));
        }
    }

    std::cerr << "[agent:" << cfg_.name << "] exhausted max_steps=" << cfg_.max_steps
              << " without a final answer\n";
    return finish(funes::max_steps_failure(cfg_.max_steps, last_tool_name));
}
